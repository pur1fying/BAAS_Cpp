#include "log/BAASLogSystem.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <limits>
#include <map>
#include <mutex>
#include <shared_mutex>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "BAASExceptions.h"
#include "BAASLogInternal.h"

BAAS_NAMESPACE_BEGIN

struct BAASLogOwnedField {
    std::string key;
    std::string str_val;
    union {
        std::int64_t i64_val = 0;
        std::uint64_t u64_val;
        double dbl_val;
        bool bool_val;
    };
    BAASLogFieldKind kind = BAASLogFieldKind::STRING;

    [[nodiscard]] BAASLogFieldView as_view() const noexcept
    {
        BAASLogFieldView out{};
        out.key = key;
        out.kind = kind;
        switch (kind) {
            case BAASLogFieldKind::STRING: out.str_val = str_val; break;
            case BAASLogFieldKind::INT64: out.i64_val = i64_val; break;
            case BAASLogFieldKind::UINT64: out.u64_val = u64_val; break;
            case BAASLogFieldKind::DOUBLE: out.dbl_val = dbl_val; break;
            case BAASLogFieldKind::BOOL: out.bool_val = bool_val; break;
        }
        return out;
    }
};

struct BAASLogBoundContext {
    std::vector<BAASLogOwnedField> fields;
};

namespace {

constexpr std::uint8_t kLevelOff = static_cast<std::uint8_t>(BAASLogLevel::OFF);
constexpr std::size_t kWorkerBatchSize = 256U;
constexpr std::size_t kInlineBuildLimit = 2048U;

void lower_atomic_floor(std::atomic<std::uint8_t>& floor_atom, BAASLogLevel level) noexcept
{
    if (level == BAASLogLevel::OFF) {
        return;
    }
    const auto target = static_cast<std::uint8_t>(level);
    std::uint8_t cur = floor_atom.load(std::memory_order_relaxed);
    while (target < cur &&
           !floor_atom.compare_exchange_weak(cur, target, std::memory_order_relaxed, std::memory_order_relaxed)) {
    }
}

void append_field_to_record(BAASLogRecord& dst, const BAASLogFieldView& fv)
{
    BAASLogRecordField out{};
    out.key_offset = dst.text_blob.size();
    out.key_len = fv.key.size();
    dst.text_blob.append(fv.key.data(), fv.key.size());
    out.kind = fv.kind;
    switch (fv.kind) {
        case BAASLogFieldKind::STRING:
            out.str_ref = BAASLogStrSpan{dst.text_blob.size(), fv.str_val.size()};
            dst.text_blob.append(fv.str_val.data(), fv.str_val.size());
            break;
        case BAASLogFieldKind::INT64: out.i64_val = fv.i64_val; break;
        case BAASLogFieldKind::UINT64: out.u64_val = fv.u64_val; break;
        case BAASLogFieldKind::DOUBLE: out.dbl_val = fv.dbl_val; break;
        case BAASLogFieldKind::BOOL: out.bool_val = fv.bool_val; break;
    }
    dst.fields.push_back(out);
}

void populate_record(
        BAASLogRecord& dst,
        std::chrono::system_clock::time_point timestamp,
        BAASLogLevel level,
        std::string_view target,
        std::string_view event,
        const std::shared_ptr<const BAASLogBoundContext>& bound,
        std::span<const BAASLogFieldView> fields,
        std::size_t text_hint
)
{
    dst.clamp_buffers();
    dst.timestamp = timestamp;
    dst.level = level;
    dst.target_len = target.size();
    dst.event_len = event.size();
    dst.text_blob.clear();
    if (dst.text_blob.capacity() < text_hint) {
        dst.text_blob.reserve(text_hint);
    }
    dst.text_blob.append(target.data(), target.size());
    dst.text_blob.append(event.data(), event.size());

    dst.fields.clear();
    dst.fields.reserve((bound ? bound->fields.size() : 0U) + fields.size());
    if (bound) {
        for (const BAASLogOwnedField& bf : bound->fields) {
            const bool overridden = std::any_of(fields.begin(), fields.end(), [&](const BAASLogFieldView& fv) {
                return fv.key == bf.key;
            });
            if (!overridden) {
                append_field_to_record(dst, bf.as_view());
            }
        }
    }
    const bool dedup = fields.size() > 1 && fields.size() <= 32;
    for (std::size_t i = 0; i < fields.size(); ++i) {
        if (dedup) {
            bool shadowed = false;
            for (std::size_t j = i + 1; j < fields.size(); ++j) {
                if (fields[j].key == fields[i].key) {
                    shadowed = true;
                    break;
                }
            }
            if (shadowed) {
                continue;
            }
        }
        append_field_to_record(dst, fields[i]);
    }
}

struct BAASLogDispatchConfig {
    std::shared_ptr<const BAASLogFormatContext> fmt_ctx;
    std::shared_ptr<BAASDailyRotatingFileSink> file_sink;
    std::shared_ptr<BAASNonBlockingStderrSink> stderr_sink;
    std::shared_ptr<BAASRingBufferSink> ring_sink;
    BAASLogFormat file_format = BAASLogFormat::JSONL;
    BAASLogFormat stderr_format = BAASLogFormat::JSONL;
    BAASLogLevel initial_file_level = BAASLogLevel::TRACE;
    BAASLogLevel initial_stderr_level = BAASLogLevel::TRACE;
    bool android_logcat = false;
};

class BAASAsyncLogQueue final {
public:
    BAASAsyncLogQueue(std::size_t capacity, BAASLogOverflowPolicy overflow_policy, BAASLogDispatchConfig dispatch)
        : capacity_(std::max<std::size_t>(capacity, 64U)),
          overflow_policy_(overflow_policy),
          dispatch_(std::move(dispatch)),
          file_level_(static_cast<std::uint8_t>(dispatch_.initial_file_level)),
          stderr_level_(static_cast<std::uint8_t>(dispatch_.initial_stderr_level))
    {
        ring_.resize(capacity_);
        batch_.resize(kWorkerBatchSize);
        jsonl_buf_.reserve(1024);
        text_buf_.reserve(512);
        worker_ = std::thread([this]() { worker_loop(); });
    }

    ~BAASAsyncLogQueue() noexcept { stop_and_join(); }
    BAASAsyncLogQueue(const BAASAsyncLogQueue&) = delete;
    BAASAsyncLogQueue& operator=(const BAASAsyncLogQueue&) = delete;

    void lower_sink_floors(BAASLogLevel level) noexcept
    {
        lower_atomic_floor(file_level_, level);
        lower_atomic_floor(stderr_level_, level);
    }

    void enqueue(
            std::chrono::system_clock::time_point timestamp,
            BAASLogLevel level,
            std::string_view target,
            std::string_view event,
            const std::shared_ptr<const BAASLogBoundContext>& bound,
            std::span<const BAASLogFieldView> fields
    )
    {
        std::size_t text_hint = target.size() + event.size();
        if (bound) {
            for (const BAASLogOwnedField& bf : bound->fields) {
                text_hint += bf.key.size() + (bf.kind == BAASLogFieldKind::STRING ? bf.str_val.size() : 0U);
            }
        }
        for (const BAASLogFieldView& fv : fields) {
            text_hint += fv.key.size() + (fv.kind == BAASLogFieldKind::STRING ? fv.str_val.size() : 0U);
        }

        BAASLogRecord staged;
        const bool build_outside = text_hint > kInlineBuildLimit;
        if (build_outside) {
            populate_record(staged, timestamp, level, target, event, bound, fields, text_hint);
        }

        bool notify_worker = false;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            if (accepting_stopped_) {
                return;
            }
            if (count_ == capacity_) {
                if (overflow_policy_ == BAASLogOverflowPolicy::BLOCK) {
                    ++block_waiters_;
                    not_full_cv_.wait(lock, [this]() { return accepting_stopped_ || count_ < capacity_; });
                    --block_waiters_;
                    if (accepting_stopped_) {
                        return;
                    }
                } else {
                    head_ = (head_ + 1) % capacity_;
                    --count_;
                    overrun_count_.fetch_add(1, std::memory_order_relaxed);
                }
            }
            notify_worker = (count_ == 0);
            BAASLogRecord& slot = ring_[(head_ + count_) % capacity_];
            if (build_outside) {
                slot = std::move(staged);
            } else {
                populate_record(slot, timestamp, level, target, event, bound, fields, text_hint);
            }
            slot.seq = ++next_enqueue_seq_;
            ++count_;
        }
        if (notify_worker) {
            not_empty_cv_.notify_one();
        }
    }

    void flush() noexcept
    {
        std::unique_lock<std::mutex> lock(mutex_);
        if (worker_stopped_) {
            return;
        }
        const std::uint64_t my_epoch = ++flush_requested_epoch_;
        pending_flushes_.emplace_back(next_enqueue_seq_, my_epoch);
        not_empty_cv_.notify_one();
        flush_cv_.wait(lock, [this, my_epoch]() { return worker_stopped_ || flush_completed_epoch_ >= my_epoch; });
    }

    void request_stop_accepting() noexcept
    {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            accepting_stopped_ = true;
        }
        not_full_cv_.notify_all();
    }

    void stop_and_join() noexcept
    {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            accepting_stopped_ = true;
            stopping_ = true;
        }
        not_full_cv_.notify_all();
        not_empty_cv_.notify_one();
        if (worker_.joinable()) {
            worker_.join();
        }
    }

    [[nodiscard]] std::size_t overrun_count() const noexcept { return overrun_count_.load(std::memory_order_relaxed); }

    void try_snapshot_pending_after(
            std::uint64_t last_ring_seq,
            std::vector<BAASLogRecord>& out_records,
            std::size_t max_total
    ) noexcept
    {
        std::unique_lock<std::mutex> lock(mutex_, std::try_to_lock);
        if (!lock.owns_lock() || count_ == 0) {
            return;
        }
        try {
            for (std::size_t i = 0; i < count_; ++i) {
                const BAASLogRecord& rec = ring_[(head_ + i) % capacity_];
                if (rec.seq > last_ring_seq) {
                    out_records.push_back(rec);
                }
            }
            if (out_records.size() > max_total) {
                out_records.erase(
                        out_records.begin(),
                        out_records.begin() + static_cast<std::ptrdiff_t>(out_records.size() - max_total));
            }
        } catch (...) {
        }
    }

private:
    void flush_sinks() noexcept
    {
        if (dispatch_.file_sink) {
            dispatch_.file_sink->flush();
        }
        if (dispatch_.stderr_sink) {
            dispatch_.stderr_sink->flush();
        }
    }

    void dispatch_record(const BAASLogRecord& rec, bool& batch_needs_file_flush) noexcept
    {
        try {
            if (dispatch_.ring_sink) {
                dispatch_.ring_sink->push(rec);
            }
            const auto rec_lvl = static_cast<std::uint8_t>(rec.level);
            const bool send_file = dispatch_.file_sink && rec_lvl >= file_level_.load(std::memory_order_relaxed);
            const bool send_stderr = (dispatch_.stderr_sink || dispatch_.android_logcat) &&
                                     rec_lvl >= stderr_level_.load(std::memory_order_relaxed);
            if (!send_file && !send_stderr) {
                return;
            }

            bool has_jsonl = false;
            bool has_text = false;
            auto get_fmt = [&](BAASLogFormat fmt) -> std::string_view {
                std::string& dst = (fmt == BAASLogFormat::JSONL) ? jsonl_buf_ : text_buf_;
                bool& ready = (fmt == BAASLogFormat::JSONL) ? has_jsonl : has_text;
                if (!ready) {
                    dst.clear();
                    baas_format_log_record(rec, *dispatch_.fmt_ctx, fmt, ts_cache_, scratch_, dst);
                    ready = true;
                }
                return dst;
            };

            if (send_file) {
                dispatch_.file_sink->write_line(rec.timestamp, get_fmt(dispatch_.file_format));
                if (rec.level >= BAASLogLevel::WARN) {
                    batch_needs_file_flush = true;
                }
            }
            if (send_stderr) {
                const std::string_view line = get_fmt(dispatch_.stderr_format);
#ifdef __ANDROID__
                baas_write_android_logcat(rec.level, line);
#else
                dispatch_.stderr_sink->write_line(line);
#endif
            }
        } catch (...) {
        }
    }

    void worker_loop() noexcept
    {
        for (;;) {
            std::size_t popped = 0;
            bool queue_now_empty = false;
            bool stopping_now = false;
            bool need_flush = false;
            std::uint64_t drained_up_to = 0;
            std::uint64_t max_flush_epoch = 0;
            {
                std::unique_lock<std::mutex> lock(mutex_);
                not_empty_cv_.wait(lock, [this]() { return count_ > 0 || stopping_ || !pending_flushes_.empty(); });
                const std::uint64_t observed_enqueued = next_enqueue_seq_;
                while (popped < kWorkerBatchSize && count_ > 0) {
                    std::swap(batch_[popped++], ring_[head_]);
                    head_ = (head_ + 1) % capacity_;
                    --count_;
                }
                queue_now_empty = (count_ == 0);
                stopping_now = stopping_;
                if (popped == 0 && stopping_now && pending_flushes_.empty()) {
                    flush_sinks();
                    worker_stopped_ = true;
                    flush_cv_.notify_all();
                    return;
                }
                drained_up_to = queue_now_empty ? observed_enqueued : batch_[popped - 1].seq;
                if (!pending_flushes_.empty() && (queue_now_empty || drained_up_to >= pending_flushes_.front().first)) {
                    need_flush = true;
                    max_flush_epoch = pending_flushes_.back().second;
                }
                if (popped > 0 && block_waiters_ > 0) {
                    not_full_cv_.notify_all();
                }
            }

            bool batch_needs_file_flush = false;
            for (std::size_t i = 0; i < popped; ++i) {
                dispatch_record(batch_[i], batch_needs_file_flush);
            }
            if (need_flush || (stopping_now && queue_now_empty)) {
                flush_sinks();
            } else if (batch_needs_file_flush && dispatch_.file_sink) {
                dispatch_.file_sink->flush();
            }
            if (need_flush) {
                std::lock_guard<std::mutex> lock(mutex_);
                while (!pending_flushes_.empty() &&
                       pending_flushes_.front().first <= drained_up_to &&
                       pending_flushes_.front().second <= max_flush_epoch) {
                    flush_completed_epoch_ = std::max(flush_completed_epoch_, pending_flushes_.front().second);
                    pending_flushes_.pop_front();
                }
                flush_cv_.notify_all();
            }
        }
    }

    std::size_t capacity_ = 8192;
    BAASLogOverflowPolicy overflow_policy_ = BAASLogOverflowPolicy::OVERRUN_OLDEST;
    BAASLogDispatchConfig dispatch_;
    std::atomic<std::uint8_t> file_level_{static_cast<std::uint8_t>(BAASLogLevel::TRACE)};
    std::atomic<std::uint8_t> stderr_level_{static_cast<std::uint8_t>(BAASLogLevel::TRACE)};

    std::mutex mutex_;
    std::condition_variable not_empty_cv_;
    std::condition_variable not_full_cv_;
    std::condition_variable flush_cv_;
    std::vector<BAASLogRecord> ring_;
    std::size_t head_ = 0;
    std::size_t count_ = 0;
    std::size_t block_waiters_ = 0;
    std::uint64_t next_enqueue_seq_ = 0;
    std::uint64_t flush_requested_epoch_ = 0;
    std::uint64_t flush_completed_epoch_ = 0;
    std::deque<std::pair<std::uint64_t, std::uint64_t>> pending_flushes_;
    bool accepting_stopped_ = false;
    bool stopping_ = false;
    bool worker_stopped_ = false;
    std::atomic<std::size_t> overrun_count_{0};

    std::vector<BAASLogRecord> batch_;
    BAASUtcTimestampCache ts_cache_;
    std::string scratch_;
    std::string jsonl_buf_;
    std::string text_buf_;
    std::thread worker_;
};

struct LogRuntimeState {
    std::shared_ptr<const BAASLogFormatContext> fmt_ctx;
    std::shared_ptr<BAASDailyRotatingFileSink> file_sink;
    std::shared_ptr<BAASNonBlockingStderrSink> stderr_sink;
    std::shared_ptr<BAASRingBufferSink> ring_sink;
    std::unique_ptr<BAASAsyncLogQueue> queue;
    BAASLogClockFn clock_fn;
    BAASLogLevel default_level = BAASLogLevel::INFO;
    bool initialized = false;

    std::mutex use_mutex;
    std::condition_variable use_done_cv;
    std::size_t active_users = 0;
    bool closing = false;
    bool stopped = false;

    [[nodiscard]] bool try_begin_use() noexcept
    {
        std::lock_guard<std::mutex> lock(use_mutex);
        if (closing) {
            return false;
        }
        ++active_users;
        return true;
    }

    void end_use() noexcept
    {
        std::lock_guard<std::mutex> lock(use_mutex);
        if (active_users > 0 && --active_users == 0 && closing) {
            use_done_cv.notify_all();
        }
    }

    void stop_and_join() noexcept
    {
        {
            std::lock_guard<std::mutex> lock(use_mutex);
            if (stopped) {
                return;
            }
            closing = true;
        }
        if (queue) {
            queue->request_stop_accepting();
        }
        {
            std::unique_lock<std::mutex> lock(use_mutex);
            use_done_cv.wait(lock, [this]() { return active_users == 0; });
            stopped = true;
        }
        if (queue) {
            queue->stop_and_join();
            queue.reset();
        }
        file_sink.reset();
        stderr_sink.reset();
        ring_sink.reset();
    }

    ~LogRuntimeState() noexcept { stop_and_join(); }
};

struct ScopedRuntimeUser {
    std::shared_ptr<LogRuntimeState> state;
    explicit ScopedRuntimeUser(std::shared_ptr<LogRuntimeState> s) noexcept : state(std::move(s)) {}
    ~ScopedRuntimeUser() noexcept { if (state) { state->end_use(); } }
    ScopedRuntimeUser(const ScopedRuntimeUser&) = delete;
    ScopedRuntimeUser& operator=(const ScopedRuntimeUser&) = delete;
};

struct LogRegistry {
    // Lock hierarchy: lifecycle_mutex -> mutex -> runtime_mutex.
    std::mutex lifecycle_mutex;
    std::mutex mutex;
    std::unordered_map<std::string, std::shared_ptr<BAASLogTargetNode>> by_target;
    std::map<std::string, BAASLogLevel> filters;
    std::shared_mutex runtime_mutex;
    std::shared_ptr<LogRuntimeState> runtime;
    std::atomic<bool> initialized{false};
};

// Immortal singleton avoids static-teardown races on registry mutexes during process exit.
LogRegistry& log_registry()
{
    static LogRegistry* instance = []() {
        auto* reg = new LogRegistry();
        (void)std::atexit([]() noexcept { BAASLogSystem::shutdown(); });
        return reg;
    }();
    return *instance;
}

bool target_matches_prefix(std::string_view target, std::string_view prefix) noexcept
{
    if (prefix.empty()) {
        return true;
    }
    return target.size() >= prefix.size() &&
           target.substr(0, prefix.size()) == prefix &&
           (target.size() == prefix.size() || target[prefix.size()] == '.');
}

BAASLogLevel resolve_target_level_locked(
        const LogRegistry& reg, std::string_view target, bool initialized, BAASLogLevel default_level
) noexcept
{
    if (!initialized) {
        return BAASLogLevel::OFF;
    }
    BAASLogLevel matched = default_level;
    bool found = false;
    std::size_t best_len = 0;
    for (const auto& [prefix, lvl] : reg.filters) {
        if (target_matches_prefix(target, prefix) && (!found || prefix.size() >= best_len)) {
            found = true;
            best_len = prefix.size();
            matched = lvl;
        }
    }
    return matched;
}

void refresh_all_target_levels_locked(LogRegistry& reg, bool initialized, BAASLogLevel default_level) noexcept
{
    for (auto& [name, node] : reg.by_target) {
        if (node) {
            const BAASLogLevel lvl = resolve_target_level_locked(reg, node->target, initialized, default_level);
            node->level.store(static_cast<std::uint8_t>(lvl), std::memory_order_relaxed);
        }
    }
}

std::string read_env_var(const char* name)
{
#ifdef _WIN32
    char* value = nullptr;
    std::size_t len = 0;
    if (_dupenv_s(&value, &len, name) != 0 || value == nullptr) {
        return {};
    }
    std::string out(value);
    std::free(value);
    return out;
#else
    const char* value = std::getenv(name);
    return value != nullptr ? std::string(value) : std::string{};
#endif
}

std::vector<std::string> collect_redaction_secrets(const BAASLogConfig& config)
{
    std::vector<std::string> secrets;
    secrets.reserve(config.redact_secrets.size() + 1);
    for (const std::string& s : config.redact_secrets) {
        if (!s.empty()) {
            secrets.push_back(s);
        }
    }
    if (config.redact_env_ipc_token) {
        if (std::string token = read_env_var("BAAS_IPC_TOKEN"); !token.empty()) {
            secrets.push_back(std::move(token));
        }
    }
    std::sort(secrets.begin(), secrets.end(), [](const std::string& a, const std::string& b) {
        return a.size() != b.size() ? a.size() > b.size() : a < b;
    });
    secrets.erase(std::unique(secrets.begin(), secrets.end()), secrets.end());
    return secrets;
}

void detach_and_stop_runtime_locked(LogRegistry& reg, bool clear_filters) noexcept
{
    std::shared_ptr<LogRuntimeState> old_state;
    {
        std::lock_guard<std::mutex> lock(reg.mutex);
        if (clear_filters) {
            reg.filters.clear();
        }
        for (auto& [name, node] : reg.by_target) {
            if (node) {
                node->level.store(kLevelOff, std::memory_order_relaxed);
            }
        }
        std::unique_lock<std::shared_mutex> wlock(reg.runtime_mutex);
        reg.initialized.store(false, std::memory_order_release);
        old_state = std::move(reg.runtime);
    }
    if (old_state) {
        old_state->stop_and_join();
    }
}

} // namespace

std::string_view baas_log_level_name(BAASLogLevel level) noexcept
{
    switch (level) {
        case BAASLogLevel::TRACE: return "trace";
        case BAASLogLevel::DEBUG: return "debug";
        case BAASLogLevel::INFO: return "info";
        case BAASLogLevel::WARN: return "warn";
        case BAASLogLevel::ERR: return "error";
        case BAASLogLevel::CRIT: return "critical";
        case BAASLogLevel::OFF:
        default: return "off";
    }
}

bool baas_try_parse_log_level(std::string_view text, BAASLogLevel& out) noexcept
{
    if (text.empty() || text.size() > 8) {
        return false;
    }
    std::array<char, 8> buf{};
    for (std::size_t i = 0; i < text.size(); ++i) {
        const auto ch = static_cast<unsigned char>(text[i]);
        buf[i] = (ch >= 'A' && ch <= 'Z') ? static_cast<char>(ch - 'A' + 'a') : static_cast<char>(ch);
    }
    const std::string_view lower(buf.data(), text.size());
    if (lower == "trace") { out = BAASLogLevel::TRACE; return true; }
    if (lower == "debug") { out = BAASLogLevel::DEBUG; return true; }
    if (lower == "info") { out = BAASLogLevel::INFO; return true; }
    if (lower == "warn" || lower == "warning") { out = BAASLogLevel::WARN; return true; }
    if (lower == "err" || lower == "error") { out = BAASLogLevel::ERR; return true; }
    if (lower == "crit" || lower == "critical" || lower == "fatal") { out = BAASLogLevel::CRIT; return true; }
    if (lower == "off" || lower == "none") { out = BAASLogLevel::OFF; return true; }
    return false;
}

bool BAASLogThrottleState::try_acquire(std::int64_t interval_ms, std::uint64_t& suppressed_out) noexcept
{
    const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
    const std::int64_t min_interval = interval_ms < 0 ? 0 : interval_ms;
    std::int64_t prev = last_emit_ms.load(std::memory_order_relaxed);
    for (;;) {
        const bool first_emit = (prev == (std::numeric_limits<std::int64_t>::min)());
        if (!first_emit && (now_ms - prev) < min_interval) {
            suppressed.fetch_add(1, std::memory_order_relaxed);
            suppressed_out = 0;
            return false;
        }
        if (last_emit_ms.compare_exchange_weak(
                    prev, now_ms, std::memory_order_acq_rel, std::memory_order_relaxed)) {
            suppressed_out = suppressed.exchange(0, std::memory_order_acq_rel);
            return true;
        }
    }
}

BAASModuleLogger::BAASModuleLogger(
        std::shared_ptr<const BAASLogTargetNode> node,
        std::shared_ptr<const BAASLogBoundContext> bound
) noexcept
    : node_(std::move(node)),
      bound_(std::move(bound))
{
}

BAASModuleLogger BAASModuleLogger::with_raw(std::span<const BAASLogFieldView> fields) const
{
    if (fields.empty()) {
        return *this;
    }
    auto next = std::make_shared<BAASLogBoundContext>();
    next->fields.reserve((bound_ ? bound_->fields.size() : 0U) + fields.size());
    if (bound_) {
        next->fields.insert(next->fields.end(), bound_->fields.begin(), bound_->fields.end());
    }
    for (const BAASLogFieldView& fv : fields) {
        BAASLogOwnedField owned{};
        owned.key.assign(fv.key.data(), fv.key.size());
        owned.kind = fv.kind;
        switch (fv.kind) {
            case BAASLogFieldKind::STRING: owned.str_val.assign(fv.str_val.data(), fv.str_val.size()); break;
            case BAASLogFieldKind::INT64: owned.i64_val = fv.i64_val; break;
            case BAASLogFieldKind::UINT64: owned.u64_val = fv.u64_val; break;
            case BAASLogFieldKind::DOUBLE: owned.dbl_val = fv.dbl_val; break;
            case BAASLogFieldKind::BOOL: owned.bool_val = fv.bool_val; break;
        }
        auto it = std::find_if(next->fields.begin(), next->fields.end(), [&](const BAASLogOwnedField& e) {
            return e.key == owned.key;
        });
        if (it != next->fields.end()) {
            *it = std::move(owned);
        } else {
            next->fields.push_back(std::move(owned));
        }
    }
    return BAASModuleLogger(node_, std::move(next));
}

void BAASModuleLogger::emit_raw(
        BAASLogLevel level, std::string_view event, std::span<const BAASLogFieldView> fields
) const noexcept
{
    if (!should_log(level)) {
        return;
    }
    try {
        LogRegistry& reg = log_registry();
        std::shared_ptr<LogRuntimeState> state;
        {
            std::shared_lock<std::shared_mutex> rlock(reg.runtime_mutex);
            state = reg.runtime;
            if (!state || !state->initialized || !state->queue || !state->try_begin_use()) {
                return;
            }
        }
        ScopedRuntimeUser guard(state);
        const auto now = state->clock_fn ? state->clock_fn() : std::chrono::system_clock::now();
        state->queue->enqueue(now, level, node_->target, event, bound_, fields);
    } catch (...) {
    }
}

BAASModuleLogger baas_get_logger(std::string_view target)
{
    LogRegistry& reg = log_registry();
    std::lock_guard<std::mutex> lock(reg.mutex);
    const std::string key(target);
    if (auto it = reg.by_target.find(key); it != reg.by_target.end() && it->second) {
        return BAASModuleLogger(it->second, nullptr);
    }
    auto node = std::make_shared<BAASLogTargetNode>();
    node->target = key;
    bool initialized = false;
    BAASLogLevel default_level = BAASLogLevel::OFF;
    {
        std::shared_lock<std::shared_mutex> rlock(reg.runtime_mutex);
        if (reg.runtime && reg.runtime->initialized) {
            initialized = true;
            default_level = reg.runtime->default_level;
        }
    }
    node->level.store(
            static_cast<std::uint8_t>(resolve_target_level_locked(reg, node->target, initialized, default_level)),
            std::memory_order_relaxed);
    reg.by_target.emplace(node->target, node);
    return BAASModuleLogger(std::move(node), nullptr);
}

void BAASLogSystem::init(const BAASLogConfig& config)
{
    LogRegistry& reg = log_registry();
    std::lock_guard<std::mutex> life_lock(reg.lifecycle_mutex);

    const bool wants_file = config.mode == BAASLogMode::FILE_ONLY || config.mode == BAASLogMode::STDERR_AND_FILE;
    const bool wants_stderr = config.mode == BAASLogMode::STDERR_ONLY || config.mode == BAASLogMode::STDERR_AND_FILE;
    if (wants_file && config.log_dir.empty()) {
        throw ValueError("BAASLogConfig::log_dir must be set when file logging is enabled");
    }

    bool had_active = false;
    {
        std::shared_lock<std::shared_mutex> rlock(reg.runtime_mutex);
        had_active = static_cast<bool>(reg.runtime);
    }
    if (had_active) {
        detach_and_stop_runtime_locked(reg, true);
    }

    auto fmt_ctx = std::make_shared<BAASLogFormatContext>();
    fmt_ctx->pid = baas_current_pid();
    fmt_ctx->role = config.role;
    fmt_ctx->config_id = config.config_id;
    fmt_ctx->run_id = config.run_id;
    fmt_ctx->redact_secrets = collect_redaction_secrets(config);
    baas_prepare_format_context(*fmt_ctx);

    auto state = std::make_shared<LogRuntimeState>();
    state->fmt_ctx = fmt_ctx;
    state->clock_fn = config.clock_fn;
    state->default_level = config.default_level;

    if (wants_file) {
        state->file_sink = std::make_shared<BAASDailyRotatingFileSink>(
                config.log_dir, config.role, config.config_id, fmt_ctx->pid, config.file_format,
                config.max_file_size_bytes, config.max_rotated_files, config.retention,
                config.sweep_on_init, config.clock_fn);
        if (config.sweep_on_init) {
            (void)baas_sweep_log_retention(
                    config.log_dir, config.retention, config.clock_fn, state->file_sink->current_file_path());
        }
    }
#ifndef __ANDROID__
    if (wants_stderr) {
        state->stderr_sink = std::make_shared<BAASNonBlockingStderrSink>(fmt_ctx, config.stderr_format, config.clock_fn);
    }
#endif
    if (config.ringbuffer_capacity > 0) {
        state->ring_sink = std::make_shared<BAASRingBufferSink>(config.ringbuffer_capacity);
    }

    // NULL_SINK with ringbuffer_capacity == 0 needs zero queue memory and zero worker thread.
    if (wants_file || wants_stderr || state->ring_sink != nullptr) {
        BAASLogDispatchConfig dispatch{
                fmt_ctx, state->file_sink, state->stderr_sink, state->ring_sink,
                config.file_format, config.stderr_format, config.file_level, config.stderr_level, false
        };
#ifdef __ANDROID__
        dispatch.android_logcat = wants_stderr;
#endif
        state->queue = std::make_unique<BAASAsyncLogQueue>(
                config.async_queue_size, config.overflow_policy, std::move(dispatch));
    }
    state->initialized = true;

    std::lock_guard<std::mutex> lock(reg.mutex);
    if (state->queue) {
        for (const auto& [prefix, lvl] : reg.filters) {
            state->queue->lower_sink_floors(lvl);
        }
    }
    {
        std::unique_lock<std::shared_mutex> wlock(reg.runtime_mutex);
        reg.runtime = state;
        reg.initialized.store(true, std::memory_order_release);
    }
    refresh_all_target_levels_locked(reg, true, state->default_level);
}

void BAASLogSystem::shutdown() noexcept
{
    try {
        LogRegistry& reg = log_registry();
        std::lock_guard<std::mutex> life_lock(reg.lifecycle_mutex);
        detach_and_stop_runtime_locked(reg, true);
    } catch (...) {
    }
}

bool BAASLogSystem::is_initialized() noexcept
{
    return log_registry().initialized.load(std::memory_order_acquire);
}

void BAASLogSystem::set_level_filter(std::string_view target_prefix, BAASLogLevel level)
{
    LogRegistry& reg = log_registry();
    std::lock_guard<std::mutex> lock(reg.mutex);
    reg.filters[std::string(target_prefix)] = level;
    bool initialized = false;
    BAASLogLevel default_level = BAASLogLevel::OFF;
    {
        std::shared_lock<std::shared_mutex> rlock(reg.runtime_mutex);
        if (reg.runtime && reg.runtime->initialized) {
            initialized = true;
            default_level = reg.runtime->default_level;
            if (reg.runtime->queue) {
                reg.runtime->queue->lower_sink_floors(level);
            }
        }
    }
    refresh_all_target_levels_locked(reg, initialized, default_level);
}

void BAASLogSystem::flush() noexcept
{
    try {
        LogRegistry& reg = log_registry();
        std::shared_ptr<LogRuntimeState> state;
        {
            std::shared_lock<std::shared_mutex> rlock(reg.runtime_mutex);
            state = reg.runtime;
            if (!state || !state->initialized || !state->queue || !state->try_begin_use()) {
                return;
            }
        }
        ScopedRuntimeUser guard(state);
        state->queue->flush();
    } catch (...) {
    }
}

bool BAASLogSystem::emergency_flush_to(const std::filesystem::path& output_path) noexcept
{
    if (output_path.empty()) {
        return false;
    }
    try {
        std::vector<BAASLogRecord> snapshot;
        std::shared_ptr<const BAASLogFormatContext> fmt_ctx;
        {
            LogRegistry& reg = log_registry();
            std::shared_lock<std::shared_mutex> rlock(reg.runtime_mutex, std::try_to_lock);
            if (!rlock.owns_lock() || !reg.runtime || !reg.runtime->ring_sink || !reg.runtime->fmt_ctx) {
                return false;
            }
            std::uint64_t last_ring_seq = 0;
            if (!reg.runtime->ring_sink->try_snapshot(snapshot, last_ring_seq)) {
                return false;
            }
            if (reg.runtime->queue) {
                reg.runtime->queue->try_snapshot_pending_after(
                        last_ring_seq, snapshot, reg.runtime->ring_sink->capacity());
            }
            fmt_ctx = reg.runtime->fmt_ctx;
        }
        BAASUtcTimestampCache ts_cache;
        std::string scratch;
        std::string output;
        output.reserve(snapshot.size() * 256U);
        for (const BAASLogRecord& rec : snapshot) {
            baas_format_log_record(rec, *fmt_ctx, BAASLogFormat::JSONL, ts_cache, scratch, output);
        }
        return baas_write_emergency_file(output_path, output);
    } catch (...) {
        return false;
    }
}

std::filesystem::path BAASLogSystem::current_log_file()
{
    LogRegistry& reg = log_registry();
    std::shared_ptr<BAASDailyRotatingFileSink> sink;
    {
        std::shared_lock<std::shared_mutex> rlock(reg.runtime_mutex);
        if (reg.runtime) {
            sink = reg.runtime->file_sink;
        }
    }
    return sink ? sink->current_file_path() : std::filesystem::path{};
}

std::uint64_t BAASLogSystem::stderr_dropped_count() noexcept
{
    LogRegistry& reg = log_registry();
    std::shared_lock<std::shared_mutex> rlock(reg.runtime_mutex);
    return (reg.runtime && reg.runtime->stderr_sink) ? reg.runtime->stderr_sink->dropped_count() : 0;
}

std::size_t BAASLogSystem::queue_overrun_count() noexcept
{
    LogRegistry& reg = log_registry();
    std::shared_lock<std::shared_mutex> rlock(reg.runtime_mutex);
    return (reg.runtime && reg.runtime->queue) ? reg.runtime->queue->overrun_count() : 0;
}

std::size_t BAASLogSystem::sweep_retention(
        const std::filesystem::path& log_dir,
        const BAASLogRetentionConfig& retention,
        const BAASLogClockFn& clock_fn,
        const std::filesystem::path& active_file
) noexcept
{
    return baas_sweep_log_retention(log_dir, retention, clock_fn, active_file);
}

BAAS_NAMESPACE_END
