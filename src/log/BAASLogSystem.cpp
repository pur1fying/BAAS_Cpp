#include "log/BAASLogSystem.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <map>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>
#include <vector>

#include <spdlog/async_logger.h>
#include <spdlog/details/os.h>
#include <spdlog/details/thread_pool.h>
#ifdef __ANDROID__
#include <spdlog/sinks/android_sink.h>
#endif

#include "BAASExceptions.h"
#include "BAASLogInternal.h"

BAAS_NAMESPACE_BEGIN

struct BAASLogTargetNode {
    std::atomic<std::uint8_t> level{static_cast<std::uint8_t>(BAASLogLevel::OFF)};
    std::string target;
};

struct BAASLogOwnedField {
    std::string key;
    BAASLogFieldKind kind = BAASLogFieldKind::STRING;
    std::string str_val;
    std::int64_t i64_val = 0;
    std::uint64_t u64_val = 0;
    double dbl_val = 0.0;
    bool bool_val = false;
};

struct BAASLogBoundContext {
    std::vector<BAASLogOwnedField> fields;
};

namespace {

constexpr std::uint8_t kLevelOff = static_cast<std::uint8_t>(BAASLogLevel::OFF);

std::atomic<bool> g_registry_destroyed{false};

struct LogRuntimeState {
    std::shared_ptr<spdlog::details::thread_pool> thread_pool;
    std::shared_ptr<spdlog::async_logger> async_logger;
    std::shared_ptr<BAASDailyRotatingFileSink> file_sink;
    std::shared_ptr<BAASNonBlockingStderrSink> stderr_sink;
    std::shared_ptr<BAASRingBufferSink> ring_sink;
    std::shared_ptr<BAASFlushFenceSink> fence_sink;
    BAASLogClockFn clock_fn;
    BAASLogLevel default_level = BAASLogLevel::INFO;
    bool initialized = false;

    ~LogRuntimeState() noexcept
    {
        try {
            if (fence_sink) {
                fence_sink->mark_shutdown();
            }
            if (async_logger) {
                async_logger->flush();
            }
            // Destroy thread pool first so the single worker drains and joins before sinks close.
            thread_pool.reset();
            async_logger.reset();
            file_sink.reset();
            stderr_sink.reset();
            ring_sink.reset();
            fence_sink.reset();
        } catch (...) {
        }
    }
};

struct LogRegistry {
    // Nodes are shared_ptr-owned so static BAASModuleLogger handles never dangle during teardown.
    std::mutex mutex;
    std::unordered_map<std::string, std::shared_ptr<BAASLogTargetNode>> by_target;
    std::map<std::string, BAASLogLevel> filters;

    std::shared_mutex runtime_mutex;
    std::shared_ptr<LogRuntimeState> runtime;

    ~LogRegistry() noexcept
    {
        g_registry_destroyed.store(true, std::memory_order_release);
        std::shared_ptr<LogRuntimeState> old_state;
        {
            std::lock_guard<std::mutex> lock(mutex);
            filters.clear();
            for (auto& [name, node] : by_target) {
                if (node) {
                    node->level.store(kLevelOff, std::memory_order_relaxed);
                }
            }
            std::unique_lock<std::shared_mutex> wlock(runtime_mutex);
            old_state = std::move(runtime);
        }
        if (old_state && old_state->fence_sink) {
            old_state->fence_sink->mark_shutdown();
        }
        old_state.reset();
    }
};

LogRegistry& log_registry()
{
    static LogRegistry instance;
    return instance;
}

bool target_matches_prefix(
        std::string_view target,
        std::string_view prefix
) noexcept
{
    if (prefix.empty()) {
        return true;
    }
    if (target.size() < prefix.size() || target.substr(0, prefix.size()) != prefix) {
        return false;
    }
    return target.size() == prefix.size() || target[prefix.size()] == '.';
}

BAASLogLevel resolve_target_level_locked(
        const LogRegistry& reg,
        std::string_view target,
        bool initialized,
        BAASLogLevel default_level
) noexcept
{
    if (!initialized) {
        return BAASLogLevel::OFF;
    }
    BAASLogLevel matched = default_level;
    bool found = false;
    std::size_t best_len = 0;
    for (const auto& [prefix, lvl] : reg.filters) {
        if (!target_matches_prefix(target, prefix)) {
            continue;
        }
        if (!found || prefix.size() >= best_len) {
            found = true;
            best_len = prefix.size();
            matched = lvl;
        }
    }
    return matched;
}

void refresh_all_target_levels_locked(
        LogRegistry& reg,
        bool initialized,
        BAASLogLevel default_level
) noexcept
{
    for (auto& [name, node] : reg.by_target) {
        if (!node) {
            continue;
        }
        const BAASLogLevel lvl =
                resolve_target_level_locked(reg, node->target, initialized, default_level);
        node->level.store(static_cast<std::uint8_t>(lvl), std::memory_order_relaxed);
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
        std::string token = read_env_var("BAAS_IPC_TOKEN");
        if (!token.empty()) {
            secrets.push_back(std::move(token));
        }
    }
    std::sort(
            secrets.begin(),
            secrets.end(),
            [](const std::string& a, const std::string& b) {
                if (a.size() != b.size()) {
                    return a.size() > b.size();
                }
                return a < b;
            }
    );
    secrets.erase(std::unique(secrets.begin(), secrets.end()), secrets.end());
    return secrets;
}

class BinaryRecordWriter {
public:
    BinaryRecordWriter(
            char* stack_buf,
            std::size_t stack_cap
    ) noexcept
        : stack_buf_(stack_buf),
          stack_cap_(stack_cap)
    {
    }

    void write_bytes(
            const void* src,
            std::size_t len
    )
    {
        if (len == 0) {
            return;
        }
        if (!use_heap_ && size_ + len <= stack_cap_) {
            std::memcpy(stack_buf_ + size_, src, len);
            size_ += len;
            return;
        }
        if (!use_heap_) {
            heap_buf_.reserve(std::max<std::size_t>(size_ + len, stack_cap_ * 2));
            heap_buf_.append(stack_buf_, size_);
            use_heap_ = true;
        }
        heap_buf_.append(static_cast<const char*>(src), len);
        size_ += len;
    }

    template <typename T>
    void write_pod(T value)
    {
        write_bytes(&value, sizeof(T));
    }

    [[nodiscard]] std::string_view view() const noexcept
    {
        return use_heap_ ? std::string_view(heap_buf_.data(), heap_buf_.size())
                         : std::string_view(stack_buf_, size_);
    }

private:
    char* stack_buf_ = nullptr;
    std::size_t stack_cap_ = 0;
    std::size_t size_ = 0;
    bool use_heap_ = false;
    std::string heap_buf_;
};

void write_field_binary(
        BinaryRecordWriter& writer,
        const BAASLogFieldView& field
)
{
    const auto key_len = static_cast<std::uint16_t>(
            std::min<std::size_t>(field.key.size(), std::numeric_limits<std::uint16_t>::max())
    );
    writer.write_pod(key_len);
    writer.write_bytes(field.key.data(), key_len);
    writer.write_pod(static_cast<std::uint8_t>(field.kind));
    switch (field.kind) {
        case BAASLogFieldKind::STRING: {
            const auto str_len = static_cast<std::uint32_t>(
                    std::min<std::size_t>(field.str_val.size(), std::numeric_limits<std::uint32_t>::max())
            );
            writer.write_pod(str_len);
            writer.write_bytes(field.str_val.data(), str_len);
            break;
        }
        case BAASLogFieldKind::INT64:
            writer.write_pod(field.i64_val);
            break;
        case BAASLogFieldKind::UINT64:
            writer.write_pod(field.u64_val);
            break;
        case BAASLogFieldKind::DOUBLE:
            writer.write_pod(field.dbl_val);
            break;
        case BAASLogFieldKind::BOOL:
            writer.write_pod(static_cast<std::uint8_t>(field.bool_val ? 1u : 0u));
            break;
    }
}

void write_owned_field_binary(
        BinaryRecordWriter& writer,
        const BAASLogOwnedField& field
)
{
    BAASLogFieldView view;
    view.key = field.key;
    view.kind = field.kind;
    view.str_val = field.str_val;
    view.i64_val = field.i64_val;
    view.u64_val = field.u64_val;
    view.dbl_val = field.dbl_val;
    view.bool_val = field.bool_val;
    write_field_binary(writer, view);
}

} // namespace

std::string_view baas_log_level_name(BAASLogLevel level) noexcept
{
    switch (level) {
        case BAASLogLevel::TRACE:
            return "trace";
        case BAASLogLevel::DEBUG:
            return "debug";
        case BAASLogLevel::INFO:
            return "info";
        case BAASLogLevel::WARN:
            return "warn";
        case BAASLogLevel::ERR:
            return "error";
        case BAASLogLevel::CRIT:
            return "critical";
        case BAASLogLevel::OFF:
        default:
            return "off";
    }
}

bool baas_try_parse_log_level(
        std::string_view text,
        BAASLogLevel& out
) noexcept
{
    std::string lower;
    lower.reserve(text.size());
    for (const char ch : text) {
        lower.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
    }
    if (lower == "trace") {
        out = BAASLogLevel::TRACE;
        return true;
    }
    if (lower == "debug") {
        out = BAASLogLevel::DEBUG;
        return true;
    }
    if (lower == "info") {
        out = BAASLogLevel::INFO;
        return true;
    }
    if (lower == "warn" || lower == "warning") {
        out = BAASLogLevel::WARN;
        return true;
    }
    if (lower == "err" || lower == "error") {
        out = BAASLogLevel::ERR;
        return true;
    }
    if (lower == "crit" || lower == "critical" || lower == "fatal") {
        out = BAASLogLevel::CRIT;
        return true;
    }
    if (lower == "off" || lower == "none") {
        out = BAASLogLevel::OFF;
        return true;
    }
    return false;
}

bool BAASLogThrottleState::try_acquire(
        std::int64_t interval_ms,
        std::uint64_t& suppressed_out
) noexcept
{
    const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()
    ).count();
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
                    prev,
                    now_ms,
                    std::memory_order_acq_rel,
                    std::memory_order_relaxed
            )) {
            suppressed_out = suppressed.exchange(0, std::memory_order_acq_rel);
            return true;
        }
    }
}

BAASModuleLogger::BAASModuleLogger(
        std::shared_ptr<const BAASLogTargetNode> node,
        std::shared_ptr<const BAASLogBoundContext> bound
) noexcept
    : level_ptr_(node ? &node->level : nullptr),
      node_(std::move(node)),
      bound_(std::move(bound))
{
}

std::string_view BAASModuleLogger::target() const noexcept
{
    return node_ != nullptr ? std::string_view(node_->target) : std::string_view{};
}

BAASModuleLogger BAASModuleLogger::with_raw(
        const BAASLogFieldView* fields,
        std::size_t field_count
) const
{
    if (field_count == 0 || fields == nullptr) {
        return *this;
    }
    auto next = std::make_shared<BAASLogBoundContext>();
    const std::size_t base_count = bound_ ? bound_->fields.size() : 0U;
    next->fields.reserve(base_count + field_count);
    if (bound_) {
        next->fields.insert(next->fields.end(), bound_->fields.begin(), bound_->fields.end());
    }
    for (std::size_t i = 0; i < field_count; ++i) {
        BAASLogOwnedField owned;
        owned.key.assign(fields[i].key.data(), fields[i].key.size());
        owned.kind = fields[i].kind;
        if (owned.kind == BAASLogFieldKind::STRING) {
            owned.str_val.assign(fields[i].str_val.data(), fields[i].str_val.size());
        }
        owned.i64_val = fields[i].i64_val;
        owned.u64_val = fields[i].u64_val;
        owned.dbl_val = fields[i].dbl_val;
        owned.bool_val = fields[i].bool_val;
        next->fields.push_back(std::move(owned));
    }
    return BAASModuleLogger(node_, std::move(next));
}

void BAASModuleLogger::emit_raw(
        BAASLogLevel level,
        std::string_view event,
        const BAASLogFieldView* fields,
        std::size_t field_count
) const noexcept
{
    if (!should_log(level) || g_registry_destroyed.load(std::memory_order_acquire)) {
        return;
    }
    try {
        LogRegistry& reg = log_registry();
        std::shared_lock<std::shared_mutex> rlock(reg.runtime_mutex);
        const auto& state = reg.runtime;
        if (!state || !state->initialized || !state->async_logger) {
            return;
        }

        std::array<char, 512> stack_buf{};
        BinaryRecordWriter writer(stack_buf.data(), stack_buf.size());
        writer.write_bytes(kBAASLogBinaryMagic.data(), kBAASLogBinaryMagic.size());

        const std::string_view target_sv = target();
        const auto target_len = static_cast<std::uint16_t>(
                std::min<std::size_t>(target_sv.size(), (std::numeric_limits<std::uint16_t>::max)())
        );
        writer.write_pod(target_len);
        writer.write_bytes(target_sv.data(), target_len);

        const auto event_len = static_cast<std::uint16_t>(
                std::min<std::size_t>(event.size(), (std::numeric_limits<std::uint16_t>::max)())
        );
        writer.write_pod(event_len);
        writer.write_bytes(event.data(), event_len);

        const std::size_t bound_count = bound_ ? bound_->fields.size() : 0U;
        const std::size_t max_fields = (std::numeric_limits<std::uint16_t>::max)();
        const std::size_t total_fields = std::min<std::size_t>(bound_count + field_count, max_fields);
        writer.write_pod(static_cast<std::uint16_t>(total_fields));

        std::size_t emitted = 0;
        if (bound_) {
            for (const BAASLogOwnedField& bf : bound_->fields) {
                if (emitted >= total_fields) {
                    break;
                }
                write_owned_field_binary(writer, bf);
                ++emitted;
            }
        }
        if (fields != nullptr) {
            for (std::size_t i = 0; i < field_count && emitted < total_fields; ++i) {
                write_field_binary(writer, fields[i]);
                ++emitted;
            }
        }

        const auto now = state->clock_fn ? state->clock_fn() : std::chrono::system_clock::now();
        const std::string_view payload = writer.view();
        state->async_logger->log(
                now,
                spdlog::source_loc{},
                baas_to_spdlog_level(level),
                spdlog::string_view_t(payload.data(), payload.size())
        );
    } catch (...) {
    }
}

BAASModuleLogger baas_get_logger(std::string_view target)
{
    if (g_registry_destroyed.load(std::memory_order_acquire)) {
        return BAASModuleLogger{};
    }
    LogRegistry& reg = log_registry();
    std::lock_guard<std::mutex> lock(reg.mutex);
    const std::string key(target);
    auto it = reg.by_target.find(key);
    if (it != reg.by_target.end() && it->second) {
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
    const BAASLogLevel eff = resolve_target_level_locked(reg, node->target, initialized, default_level);
    node->level.store(static_cast<std::uint8_t>(eff), std::memory_order_relaxed);
    reg.by_target.emplace(node->target, node);
    return BAASModuleLogger(std::move(node), nullptr);
}

void BAASLogSystem::init(const BAASLogConfig& config)
{
    if (g_registry_destroyed.load(std::memory_order_acquire)) {
        return;
    }
    shutdown();

    const bool wants_file =
            (config.mode == BAASLogMode::FILE_ONLY || config.mode == BAASLogMode::STDERR_AND_FILE);
    const bool wants_stderr =
            (config.mode == BAASLogMode::STDERR_ONLY || config.mode == BAASLogMode::STDERR_AND_FILE);

    if (wants_file && config.log_dir.empty()) {
        throw ValueError("BAASLogConfig::log_dir must be set when file logging is enabled");
    }

    auto fmt_ctx = std::make_shared<BAASLogFormatContext>();
    fmt_ctx->pid = static_cast<std::int64_t>(spdlog::details::os::pid());
    fmt_ctx->role = config.role;
    fmt_ctx->config_id = config.config_id;
    fmt_ctx->run_id = config.run_id;
    fmt_ctx->redact_secrets = collect_redaction_secrets(config);

    auto state = std::make_shared<LogRuntimeState>();
    state->clock_fn = config.clock_fn;
    state->default_level = config.default_level;

    std::vector<spdlog::sink_ptr> sinks;

    if (wants_file) {
        state->file_sink = std::make_shared<BAASDailyRotatingFileSink>(
                config.log_dir,
                config.role,
                config.config_id,
                fmt_ctx->pid,
                config.file_format,
                config.max_file_size_bytes,
                config.max_rotated_files,
                config.clock_fn
        );
        state->file_sink->set_formatter(std::make_unique<BAASLogFormatter>(fmt_ctx, config.file_format));
        state->file_sink->set_level(baas_to_spdlog_level(config.file_level));
        sinks.push_back(state->file_sink);

        if (config.sweep_on_init) {
            (void)baas_sweep_log_retention(
                    config.log_dir,
                    config.retention,
                    config.clock_fn,
                    state->file_sink->current_file_path()
            );
        }
    }

#ifdef __ANDROID__
    if (wants_stderr) {
        auto android_sink = std::make_shared<spdlog::sinks::android_sink_mt>("BAAS");
        android_sink->set_formatter(std::make_unique<BAASLogFormatter>(fmt_ctx, config.stderr_format));
        android_sink->set_level(baas_to_spdlog_level(config.stderr_level));
        sinks.push_back(std::move(android_sink));
    }
#else
    if (wants_stderr) {
        state->stderr_sink = std::make_shared<BAASNonBlockingStderrSink>(
                fmt_ctx,
                config.stderr_format,
                config.clock_fn
        );
        state->stderr_sink->set_formatter(std::make_unique<BAASLogFormatter>(fmt_ctx, config.stderr_format));
        state->stderr_sink->set_level(baas_to_spdlog_level(config.stderr_level));
        sinks.push_back(state->stderr_sink);
    }
#endif

    if (config.ringbuffer_capacity > 0) {
        state->ring_sink = std::make_shared<BAASRingBufferSink>(config.ringbuffer_capacity);
        state->ring_sink->set_formatter(std::make_unique<BAASLogFormatter>(fmt_ctx, BAASLogFormat::JSONL));
        state->ring_sink->set_level(spdlog::level::trace);
        sinks.push_back(state->ring_sink);
    }

    std::weak_ptr<BAASDailyRotatingFileSink> weak_file = state->file_sink;
    std::weak_ptr<BAASNonBlockingStderrSink> weak_stderr = state->stderr_sink;
    state->fence_sink = std::make_shared<BAASFlushFenceSink>([weak_file, weak_stderr]() {
        if (auto fs = weak_file.lock()) {
            fs->flush();
        }
        if (auto ss = weak_stderr.lock()) {
            ss->flush();
        }
    });
    state->fence_sink->set_level(spdlog::level::trace);
    sinks.push_back(state->fence_sink);

    const std::size_t q_size = std::max<std::size_t>(config.async_queue_size, 64U);
    state->thread_pool = std::make_shared<spdlog::details::thread_pool>(q_size, 1U);
    const auto overflow = (config.overflow_policy == BAASLogOverflowPolicy::BLOCK)
                                  ? spdlog::async_overflow_policy::block
                                  : spdlog::async_overflow_policy::overrun_oldest;

    state->async_logger = std::make_shared<spdlog::async_logger>(
            "baas",
            sinks.begin(),
            sinks.end(),
            state->thread_pool,
            overflow
    );
    state->async_logger->set_level(spdlog::level::trace);
    state->initialized = true;

    LogRegistry& reg = log_registry();
    {
        std::lock_guard<std::mutex> lock(reg.mutex);
        {
            std::unique_lock<std::shared_mutex> wlock(reg.runtime_mutex);
            reg.runtime = state;
        }
        refresh_all_target_levels_locked(reg, true, state->default_level);
    }
}

void BAASLogSystem::shutdown() noexcept
{
    if (g_registry_destroyed.load(std::memory_order_acquire)) {
        return;
    }
    try {
        LogRegistry& reg = log_registry();
        std::shared_ptr<LogRuntimeState> old_state;
        {
            std::lock_guard<std::mutex> lock(reg.mutex);
            reg.filters.clear();
            for (auto& [name, node] : reg.by_target) {
                if (node) {
                    node->level.store(kLevelOff, std::memory_order_relaxed);
                }
            }
            std::unique_lock<std::shared_mutex> wlock(reg.runtime_mutex);
            old_state = std::move(reg.runtime);
        }
        if (old_state && old_state->fence_sink) {
            old_state->fence_sink->mark_shutdown();
        }
        // Resetting old_state runs ~LogRuntimeState() once no flush() waiter holds it.
        old_state.reset();
    } catch (...) {
    }
}

bool BAASLogSystem::is_initialized() noexcept
{
    if (g_registry_destroyed.load(std::memory_order_acquire)) {
        return false;
    }
    LogRegistry& reg = log_registry();
    std::shared_lock<std::shared_mutex> rlock(reg.runtime_mutex);
    return reg.runtime && reg.runtime->initialized;
}

void BAASLogSystem::set_level_filter(
        std::string_view target_prefix,
        BAASLogLevel level
)
{
    if (g_registry_destroyed.load(std::memory_order_acquire)) {
        return;
    }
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
        }
    }
    refresh_all_target_levels_locked(reg, initialized, default_level);
}

void BAASLogSystem::clear_level_filters()
{
    if (g_registry_destroyed.load(std::memory_order_acquire)) {
        return;
    }
    LogRegistry& reg = log_registry();
    std::lock_guard<std::mutex> lock(reg.mutex);
    reg.filters.clear();

    bool initialized = false;
    BAASLogLevel default_level = BAASLogLevel::OFF;
    {
        std::shared_lock<std::shared_mutex> rlock(reg.runtime_mutex);
        if (reg.runtime && reg.runtime->initialized) {
            initialized = true;
            default_level = reg.runtime->default_level;
        }
    }
    refresh_all_target_levels_locked(reg, initialized, default_level);
}

void BAASLogSystem::flush() noexcept
{
    if (g_registry_destroyed.load(std::memory_order_acquire)) {
        return;
    }
    try {
        LogRegistry& reg = log_registry();
        std::shared_ptr<LogRuntimeState> state;
        {
            std::shared_lock<std::shared_mutex> rlock(reg.runtime_mutex);
            state = reg.runtime;
        }
        if (!state || !state->initialized || !state->async_logger || !state->fence_sink) {
            return;
        }
        const auto logger = state->async_logger;
        const auto fence = state->fence_sink;
        std::uint64_t target_epoch = 0;
        {
            std::lock_guard<std::mutex> post_lock(fence->post_mutex());
            if (fence->is_shutdown()) {
                return;
            }
            target_epoch = fence->allocate_epoch();
            logger->flush();
        }
        for (int attempt = 0; attempt < 50; ++attempt) {
            if (fence->wait_for_epoch(target_epoch, std::chrono::milliseconds(5))) {
                return;
            }
            if (fence->is_shutdown()) {
                return;
            }
            fence->request_inline_flush(target_epoch);
            logger->flush();
        }
    } catch (...) {
    }
}

bool BAASLogSystem::emergency_flush_to(const std::filesystem::path& output_path) noexcept
{
    if (g_registry_destroyed.load(std::memory_order_acquire)) {
        return false;
    }
    try {
        LogRegistry& reg = log_registry();
        std::shared_lock<std::shared_mutex> rlock(reg.runtime_mutex, std::try_to_lock);
        if (!rlock.owns_lock() || !reg.runtime || !reg.runtime->ring_sink) {
            return false;
        }
        return reg.runtime->ring_sink->try_emergency_flush_to(output_path);
    } catch (...) {
        return false;
    }
}

std::filesystem::path BAASLogSystem::current_log_file()
{
    if (g_registry_destroyed.load(std::memory_order_acquire)) {
        return {};
    }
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
    if (g_registry_destroyed.load(std::memory_order_acquire)) {
        return 0;
    }
    LogRegistry& reg = log_registry();
    std::shared_lock<std::shared_mutex> rlock(reg.runtime_mutex);
    if (!reg.runtime || !reg.runtime->stderr_sink) {
        return 0;
    }
    return reg.runtime->stderr_sink->dropped_count();
}

std::size_t BAASLogSystem::queue_overrun_count() noexcept
{
    if (g_registry_destroyed.load(std::memory_order_acquire)) {
        return 0;
    }
    LogRegistry& reg = log_registry();
    std::shared_lock<std::shared_mutex> rlock(reg.runtime_mutex);
    if (!reg.runtime || !reg.runtime->thread_pool) {
        return 0;
    }
    return reg.runtime->thread_pool->overrun_counter();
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
