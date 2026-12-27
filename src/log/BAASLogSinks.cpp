#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "BAASLogInternal.h"

#include <algorithm>
#include <charconv>
#include <cstdio>
#include <ctime>

#include <spdlog/pattern_formatter.h>

#include "utils/BAASTextUtil.h"

BAAS_NAMESPACE_BEGIN

namespace {

std::tm to_local_tm(std::time_t t) noexcept
{
    std::tm out{};
#ifdef _WIN32
    localtime_s(&out, &t);
#else
    localtime_r(&t, &out);
#endif
    return out;
}

std::string sanitize_filename_token(std::string_view token)
{
    const std::string valid_utf8 = BAASTextUtil::sanitize_utf8(token);
    std::string out;
    out.reserve(valid_utf8.size());
    for (const char ch : valid_utf8) {
        const auto byte = static_cast<unsigned char>(ch);
        if (byte < 0x20u || ch == '<' || ch == '>' || ch == ':' || ch == '"' ||
            ch == '/' || ch == '\\' || ch == '|' || ch == '?' || ch == '*') {
            out.push_back('_');
        } else {
            out.push_back(ch);
        }
    }
    return out;
}

std::string format_two_digits(int value)
{
    const int v = value < 0 ? 0 : (value % 100);
    std::string s(2, '0');
    s[0] = static_cast<char>('0' + (v / 10));
    s[1] = static_cast<char>('0' + (v % 10));
    return s;
}

std::string format_day_folder(const std::tm& local_tm)
{
    return std::to_string(local_tm.tm_year + 1900) + "-" +
           format_two_digits(local_tm.tm_mon + 1) + "-" +
           format_two_digits(local_tm.tm_mday);
}

std::string format_hms(const std::tm& local_tm)
{
    return format_two_digits(local_tm.tm_hour) +
           format_two_digits(local_tm.tm_min) +
           format_two_digits(local_tm.tm_sec);
}

std::FILE* open_log_file_native(
        const std::filesystem::path& path,
        bool truncate
) noexcept
{
#ifdef _WIN32
    const wchar_t* mode = truncate ? L"wb" : L"ab";
    std::FILE* fp = nullptr;
    if (_wfopen_s(&fp, path.c_str(), mode) != 0) {
        return nullptr;
    }
    return fp;
#else
    const char* mode = truncate ? "wb" : "ab";
    return std::fopen(path.c_str(), mode);
#endif
}

std::filesystem::path rotated_path(
        const std::filesystem::path& base_path,
        std::size_t index
)
{
    if (index == 0) {
        return base_path;
    }
    const auto parent = base_path.parent_path();
    const auto stem = BAASTextUtil::path_to_utf8(base_path.stem());
    const auto ext = BAASTextUtil::path_to_utf8(base_path.extension());
    return parent / BAASTextUtil::utf8_to_path(stem + "." + std::to_string(index) + ext);
}

bool parse_day_folder_name(
        std::string_view name,
        std::chrono::system_clock::time_point& out_tp
) noexcept
{
    if (name.size() != 10 || name[4] != '-' || name[7] != '-') {
        return false;
    }
    int year = 0;
    int month = 0;
    int day = 0;
    const auto r1 = std::from_chars(name.data(), name.data() + 4, year);
    const auto r2 = std::from_chars(name.data() + 5, name.data() + 7, month);
    const auto r3 = std::from_chars(name.data() + 8, name.data() + 10, day);
    if (r1.ec != std::errc{} || r2.ec != std::errc{} || r3.ec != std::errc{} ||
        r1.ptr != name.data() + 4 || r2.ptr != name.data() + 7 || r3.ptr != name.data() + 10) {
        return false;
    }
    if (year < 1970 || month < 1 || month > 12 || day < 1 || day > 31) {
        return false;
    }
    std::tm tm_val{};
    tm_val.tm_year = year - 1900;
    tm_val.tm_mon = month - 1;
    tm_val.tm_mday = day;
    tm_val.tm_hour = 23;
    tm_val.tm_min = 59;
    tm_val.tm_sec = 59;
    tm_val.tm_isdst = -1;
    const std::time_t tt = std::mktime(&tm_val);
    if (tt == static_cast<std::time_t>(-1)) {
        return false;
    }
    out_tp = std::chrono::system_clock::from_time_t(tt);
    return true;
}

bool is_log_file_candidate(const std::filesystem::path& path)
{
    const std::string ext = BAASTextUtil::path_to_utf8(path.extension());
    return ext == ".jsonl" || ext == ".log";
}

bool try_remove_unlocked_log_file(const std::filesystem::path& path) noexcept
{
#ifdef _WIN32
    // Atomically mark for removal under exclusive share mode so locked peer files are skipped cleanly.
    HANDLE handle = CreateFileW(
            path.c_str(),
            DELETE,
            0,
            nullptr,
            OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL | FILE_FLAG_DELETE_ON_CLOSE,
            nullptr
    );
    if (handle == INVALID_HANDLE_VALUE) {
        return false;
    }
    CloseHandle(handle);
    return true;
#else
    const int fd = ::open(path.c_str(), O_RDONLY);
    if (fd < 0) {
        return false;
    }
    if (::flock(fd, LOCK_EX | LOCK_NB) != 0) {
        ::close(fd);
        return false;
    }
    std::error_code ec;
    const bool removed = std::filesystem::remove(path, ec) && !ec;
    (void)::flock(fd, LOCK_UN);
    ::close(fd);
    return removed;
#endif
}

std::chrono::system_clock::time_point file_time_to_system_clock(
        std::filesystem::file_time_type ftime
) noexcept
{
    const auto now_file = std::filesystem::file_time_type::clock::now();
    const auto now_sys = std::chrono::system_clock::now();
    return std::chrono::time_point_cast<std::chrono::system_clock::duration>(
            ftime - now_file + now_sys
    );
}

} // namespace

BAASDailyRotatingFileSink::BAASDailyRotatingFileSink(
        std::filesystem::path log_dir,
        std::string role,
        std::string config_id,
        std::int64_t pid,
        BAASLogFormat file_format,
        std::size_t max_file_size_bytes,
        std::size_t max_rotated_files,
        BAASLogClockFn clock_fn
)
    : log_dir_(std::move(log_dir)),
      safe_role_(sanitize_filename_token(role.empty() ? std::string_view("app") : std::string_view(role))),
      safe_config_id_(sanitize_filename_token(config_id)),
      pid_(pid),
      ext_(file_format == BAASLogFormat::JSONL ? ".jsonl" : ".log"),
      max_file_size_bytes_(std::max<std::size_t>(max_file_size_bytes, 1024U)),
      max_rotated_files_(max_rotated_files),
      clock_fn_(std::move(clock_fn)),
      io_buffer_(64U * 1024U)
{
    const auto now = clock_fn_ ? clock_fn_() : std::chrono::system_clock::now();
    open_for_time_locked(now);
}

BAASDailyRotatingFileSink::~BAASDailyRotatingFileSink() noexcept
{
    close_file_locked();
}

std::filesystem::path BAASDailyRotatingFileSink::current_file_path() const
{
    std::lock_guard<std::mutex> lock(path_mutex_);
    return current_path_;
}

void BAASDailyRotatingFileSink::open_for_time_locked(std::chrono::system_clock::time_point tp)
{
    const std::time_t tt = std::chrono::system_clock::to_time_t(tp);
    const std::tm local_tm = to_local_tm(tt);
    const std::string day_dir_name = format_day_folder(local_tm);
    const std::filesystem::path day_dir = log_dir_ / BAASTextUtil::utf8_to_path(day_dir_name);

    std::error_code ec;
    std::filesystem::create_directories(day_dir, ec);

    std::string stem = safe_role_;
    if (!safe_config_id_.empty()) {
        stem += "-";
        stem += safe_config_id_;
    }
    stem += "-";
    stem += format_hms(local_tm);
    stem += "-pid";
    stem += std::to_string(pid_);

    close_file_locked();

    active_base_path_ = day_dir / BAASTextUtil::utf8_to_path(stem + ext_);
    file_ = open_log_file_native(active_base_path_, false);
    if (file_ != nullptr) {
        (void)std::setvbuf(file_, io_buffer_.data(), _IOFBF, io_buffer_.size());
#ifndef _WIN32
        (void)::flock(fileno(file_), LOCK_EX | LOCK_NB);
#endif
    }
    current_size_ = 0;
    std::error_code size_ec;
    if (std::filesystem::is_regular_file(active_base_path_, size_ec) && !size_ec) {
        current_size_ = static_cast<std::size_t>(std::filesystem::file_size(active_base_path_, size_ec));
        if (size_ec) {
            current_size_ = 0;
        }
    }

    active_year_ = local_tm.tm_year;
    active_month_ = local_tm.tm_mon;
    active_day_ = local_tm.tm_mday;

    {
        std::lock_guard<std::mutex> path_lock(path_mutex_);
        current_path_ = active_base_path_;
    }
}

void BAASDailyRotatingFileSink::rotate_size_locked()
{
    close_file_locked();

    std::error_code ec;
    if (max_rotated_files_ > 0) {
        for (std::size_t i = max_rotated_files_; i > 0; --i) {
            const auto src = rotated_path(active_base_path_, i - 1);
            const auto dst = rotated_path(active_base_path_, i);
            if (!std::filesystem::exists(src, ec) || ec) {
                ec.clear();
                continue;
            }
            std::filesystem::remove(dst, ec);
            ec.clear();
            std::filesystem::rename(src, dst, ec);
            ec.clear();
        }
    }

    file_ = open_log_file_native(active_base_path_, true);
    if (file_ != nullptr) {
        (void)std::setvbuf(file_, io_buffer_.data(), _IOFBF, io_buffer_.size());
#ifndef _WIN32
        (void)::flock(fileno(file_), LOCK_EX | LOCK_NB);
#endif
    }
    current_size_ = 0;
}

void BAASDailyRotatingFileSink::close_file_locked() noexcept
{
    if (file_ != nullptr) {
        (void)std::fflush(file_);
#ifndef _WIN32
        (void)::flock(fileno(file_), LOCK_UN);
#endif
        (void)std::fclose(file_);
        file_ = nullptr;
    }
}

void BAASDailyRotatingFileSink::sink_it_(const spdlog::details::log_msg& msg)
{
    const std::time_t tt = std::chrono::system_clock::to_time_t(msg.time);
    const std::tm local_tm = to_local_tm(tt);
    if (file_ == nullptr ||
        local_tm.tm_year != active_year_ ||
        local_tm.tm_mon != active_month_ ||
        local_tm.tm_mday != active_day_) {
        open_for_time_locked(msg.time);
    }
    if (file_ == nullptr) {
        return;
    }

    spdlog::memory_buf_t formatted;
    base_sink<std::mutex>::formatter_->format(msg, formatted);

    if (current_size_ > 0 && current_size_ + formatted.size() > max_file_size_bytes_) {
        rotate_size_locked();
        if (file_ == nullptr) {
            return;
        }
    }

    const std::size_t written = std::fwrite(formatted.data(), 1, formatted.size(), file_);
    current_size_ += written;
    if (msg.level >= spdlog::level::warn) {
        (void)std::fflush(file_);
    }
}

void BAASDailyRotatingFileSink::flush_()
{
    if (file_ != nullptr) {
        (void)std::fflush(file_);
    }
}

BAASNonBlockingStderrSink::BAASNonBlockingStderrSink(
        std::shared_ptr<const BAASLogFormatContext> ctx,
        BAASLogFormat format,
        BAASLogClockFn clock_fn
)
    : ctx_(std::move(ctx)),
      format_(format),
      clock_fn_(std::move(clock_fn))
{
#ifdef _WIN32
    HANDLE handle = GetStdHandle(STD_ERROR_HANDLE);
    stderr_handle_ = handle;
    chunk_limit_ = 4096U;
    if (handle != nullptr && handle != INVALID_HANDLE_VALUE &&
        GetFileType(handle) == FILE_TYPE_PIPE) {
        is_pipe_ = true;
        DWORD mode = PIPE_NOWAIT;
        (void)SetNamedPipeHandleState(handle, &mode, nullptr, nullptr);
    }
#else
    stderr_fd_ = STDERR_FILENO;
    chunk_limit_ = 4096U;
    struct stat st{};
    if (::fstat(stderr_fd_, &st) == 0 && (S_ISFIFO(st.st_mode) || S_ISSOCK(st.st_mode))) {
        is_pipe_ = true;
        const int flags = ::fcntl(stderr_fd_, F_GETFL, 0);
        if (flags >= 0) {
            (void)::fcntl(stderr_fd_, F_SETFL, flags | O_NONBLOCK);
        }
        const long pipe_buf = ::fpathconf(stderr_fd_, _PC_PIPE_BUF);
        chunk_limit_ = pipe_buf > 0
                               ? std::min<std::size_t>(4096U, static_cast<std::size_t>(pipe_buf))
                               : 512U;
    }
#endif
}

std::size_t BAASNonBlockingStderrSink::write_nonblocking_chunk_locked(
        const char* data,
        std::size_t len,
        bool& would_block
) noexcept
{
    would_block = false;
    const std::size_t to_write = std::min<std::size_t>(len, chunk_limit_);
#ifdef _WIN32
    auto handle = static_cast<HANDLE>(stderr_handle_);
    if (handle == nullptr || handle == INVALID_HANDLE_VALUE) {
        would_block = true;
        return 0;
    }
    DWORD written = 0;
    const BOOL ok = WriteFile(handle, data, static_cast<DWORD>(to_write), &written, nullptr);
    if (!ok) {
        would_block = true;
        return 0;
    }
    if (written == 0 && is_pipe_) {
        would_block = true;
    }
    return static_cast<std::size_t>(written);
#else
    for (;;) {
        const ssize_t written = ::write(stderr_fd_, data, to_write);
        if (written > 0) {
            return static_cast<std::size_t>(written);
        }
        if (written < 0 && errno == EINTR) {
            continue;
        }
        would_block = true;
        return 0;
    }
#endif
}

bool BAASNonBlockingStderrSink::try_drain_pending_locked() noexcept
{
    while (pending_offset_ < pending_line_.size()) {
        bool would_block = false;
        const std::size_t written = write_nonblocking_chunk_locked(
                pending_line_.data() + pending_offset_,
                pending_line_.size() - pending_offset_,
                would_block
        );
        pending_offset_ += written;
        if (written == 0 || would_block) {
            return false;
        }
    }
    pending_line_.clear();
    pending_offset_ = 0;
    return true;
}

bool BAASNonBlockingStderrSink::try_write_line_locked(std::string_view line) noexcept
{
    if (line.empty()) {
        return true;
    }
    std::size_t offset = 0;
    while (offset < line.size()) {
        bool would_block = false;
        const std::size_t written = write_nonblocking_chunk_locked(
                line.data() + offset,
                line.size() - offset,
                would_block
        );
        offset += written;
        if (written == 0 || would_block) {
            if (offset == 0) {
                return false;
            }
            // Partial write started: latch the exact remaining tail so no line is ever torn.
            pending_line_.assign(line.data() + offset, line.size() - offset);
            pending_offset_ = 0;
            return true;
        }
    }
    return true;
}

void BAASNonBlockingStderrSink::maybe_emit_drop_warning_locked(bool force_now) noexcept
{
    if (unreported_drops_ == 0 || !pending_line_.empty() || !ctx_) {
        return;
    }
    const auto now_steady = std::chrono::steady_clock::now();
    if (!force_now && has_warned_ &&
        (now_steady - last_warn_time_) < std::chrono::seconds(5)) {
        return;
    }
    const auto now_sys = clock_fn_ ? clock_fn_() : std::chrono::system_clock::now();
    const std::string warn_line =
            baas_format_drop_warning_line(now_sys, *ctx_, format_, unreported_drops_);
    if (try_write_line_locked(warn_line)) {
        unreported_drops_ = 0;
        last_warn_time_ = now_steady;
        has_warned_ = true;
    }
}

void BAASNonBlockingStderrSink::sink_it_(const spdlog::details::log_msg& msg)
{
    if (!try_drain_pending_locked()) {
        dropped_total_.fetch_add(1, std::memory_order_relaxed);
        ++unreported_drops_;
        return;
    }

    maybe_emit_drop_warning_locked(false);
    if (!pending_line_.empty()) {
        dropped_total_.fetch_add(1, std::memory_order_relaxed);
        ++unreported_drops_;
        return;
    }

    spdlog::memory_buf_t formatted;
    base_sink<std::mutex>::formatter_->format(msg, formatted);
    const std::string_view line(formatted.data(), formatted.size());
    if (!try_write_line_locked(line)) {
        dropped_total_.fetch_add(1, std::memory_order_relaxed);
        ++unreported_drops_;
    }
}

void BAASNonBlockingStderrSink::flush_()
{
    if (try_drain_pending_locked()) {
        maybe_emit_drop_warning_locked(true);
    }
}

BAASRingBufferSink::BAASRingBufferSink(std::size_t capacity)
    : formatter_(std::make_unique<spdlog::pattern_formatter>()),
      ring_(std::max<std::size_t>(capacity, 1U))
{
}

void BAASRingBufferSink::log(const spdlog::details::log_msg& msg)
{
    std::lock_guard<std::mutex> lock(mutex_);
    spdlog::memory_buf_t formatted;
    if (formatter_) {
        formatter_->format(msg, formatted);
    }
    ring_.push_back(std::string(formatted.data(), formatted.size()));
}

void BAASRingBufferSink::flush()
{
}

void BAASRingBufferSink::set_pattern(const std::string& pattern)
{
    std::lock_guard<std::mutex> lock(mutex_);
    formatter_ = std::make_unique<spdlog::pattern_formatter>(pattern);
}

void BAASRingBufferSink::set_formatter(std::unique_ptr<spdlog::formatter> sink_formatter)
{
    std::lock_guard<std::mutex> lock(mutex_);
    formatter_ = std::move(sink_formatter);
}

bool BAASRingBufferSink::try_emergency_flush_to(const std::filesystem::path& output_path) noexcept
{
    if (output_path.empty()) {
        return false;
    }
    std::unique_lock<std::mutex> lock(mutex_, std::try_to_lock);
    if (!lock.owns_lock()) {
        return false;
    }
    try {
        std::error_code ec;
        if (output_path.has_parent_path()) {
            std::filesystem::create_directories(output_path.parent_path(), ec);
        }
        std::FILE* fp = open_log_file_native(output_path, true);
        if (fp == nullptr) {
            return false;
        }
        const std::size_t count = ring_.size();
        for (std::size_t i = 0; i < count; ++i) {
            const std::string& line = ring_.at(i);
            if (!line.empty()) {
                (void)std::fwrite(line.data(), 1, line.size(), fp);
            }
        }
        (void)std::fflush(fp);
        (void)std::fclose(fp);
        return true;
    } catch (...) {
        return false;
    }
}

BAASFlushFenceSink::BAASFlushFenceSink(std::function<void()> flush_peers)
    : flush_peers_(std::move(flush_peers))
{
}

void BAASFlushFenceSink::log(const spdlog::details::log_msg&)
{
    const std::uint64_t target = inline_flush_target_.exchange(0, std::memory_order_acq_rel);
    if (target == 0) {
        return;
    }
    if (flush_peers_) {
        flush_peers_();
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (completed_epoch_ < target) {
            completed_epoch_ = target;
        }
    }
    cv_.notify_all();
}

void BAASFlushFenceSink::flush()
{
    const std::uint64_t target = inline_flush_target_.exchange(0, std::memory_order_acq_rel);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        ++completed_epoch_;
        if (completed_epoch_ < target) {
            completed_epoch_ = target;
        }
    }
    cv_.notify_all();
}

void BAASFlushFenceSink::set_pattern(const std::string&)
{
}

void BAASFlushFenceSink::set_formatter(std::unique_ptr<spdlog::formatter>)
{
}

std::uint64_t BAASFlushFenceSink::allocate_epoch() noexcept
{
    std::lock_guard<std::mutex> lock(mutex_);
    return ++requested_epoch_;
}

void BAASFlushFenceSink::request_inline_flush(std::uint64_t target_epoch) noexcept
{
    std::uint64_t cur = inline_flush_target_.load(std::memory_order_relaxed);
    while (cur < target_epoch &&
           !inline_flush_target_.compare_exchange_weak(
                   cur, target_epoch, std::memory_order_release, std::memory_order_relaxed
           )) {
    }
}

void BAASFlushFenceSink::mark_shutdown() noexcept
{
    {
        std::lock_guard<std::mutex> lock(mutex_);
        shutdown_ = true;
    }
    cv_.notify_all();
}

bool BAASFlushFenceSink::is_shutdown() const noexcept
{
    std::lock_guard<std::mutex> lock(mutex_);
    return shutdown_;
}

bool BAASFlushFenceSink::wait_for_epoch(
        std::uint64_t target_epoch,
        std::chrono::milliseconds timeout
) noexcept
{
    std::unique_lock<std::mutex> lock(mutex_);
    return cv_.wait_for(lock, timeout, [&]() {
        return shutdown_ || completed_epoch_ >= target_epoch;
    });
}

std::size_t baas_sweep_log_retention(
        const std::filesystem::path& log_dir,
        const BAASLogRetentionConfig& retention,
        const BAASLogClockFn& clock_fn,
        const std::filesystem::path& active_file
) noexcept
{
    if (log_dir.empty()) {
        return 0;
    }
    try {
        std::error_code ec;
        if (!std::filesystem::is_directory(log_dir, ec) || ec) {
            return 0;
        }

        const auto now = clock_fn ? clock_fn() : std::chrono::system_clock::now();
        const std::filesystem::path norm_active =
                active_file.empty() ? std::filesystem::path{} : active_file.lexically_normal();
        const std::filesystem::path active_dir =
                norm_active.empty() ? std::filesystem::path{} : norm_active.parent_path();

        struct CandidateFile {
            std::filesystem::path path;
            std::uint64_t size_bytes = 0;
            std::chrono::system_clock::time_point effective_time;
        };

        std::vector<CandidateFile> candidates;
        std::vector<std::filesystem::path> day_dirs;

        auto collect_file = [&](const std::filesystem::directory_entry& entry,
                                bool has_day_tp,
                                std::chrono::system_clock::time_point day_tp) {
            std::error_code item_ec;
            if (entry.is_symlink(item_ec) || item_ec ||
                !entry.is_regular_file(item_ec) || item_ec) {
                return;
            }
            const auto p = entry.path().lexically_normal();
            if (!is_log_file_candidate(p) || (!norm_active.empty() && p == norm_active)) {
                return;
            }
            const auto sz = entry.file_size(item_ec);
            if (item_ec) {
                return;
            }
            const auto ftime = entry.last_write_time(item_ec);
            std::chrono::system_clock::time_point eff_tp =
                    item_ec ? now : file_time_to_system_clock(ftime);
            if (has_day_tp && day_tp < eff_tp) {
                eff_tp = day_tp;
            }
            candidates.push_back(CandidateFile{p, static_cast<std::uint64_t>(sz), eff_tp});
        };

        for (const auto& entry : std::filesystem::directory_iterator(log_dir, ec)) {
            if (ec) {
                break;
            }
            std::error_code entry_ec;
            if (entry.is_symlink(entry_ec) || entry_ec) {
                continue;
            }
            if (entry.is_directory(entry_ec) && !entry_ec) {
                const std::string dir_name = BAASTextUtil::path_to_utf8(entry.path().filename());
                std::chrono::system_clock::time_point day_tp{};
                const bool is_day_dir = parse_day_folder_name(dir_name, day_tp);
                if (is_day_dir) {
                    day_dirs.push_back(entry.path().lexically_normal());
                }
                std::error_code sub_ec;
                for (const auto& sub : std::filesystem::directory_iterator(entry.path(), sub_ec)) {
                    if (sub_ec) {
                        break;
                    }
                    collect_file(sub, is_day_dir, day_tp);
                }
            } else {
                collect_file(entry, false, now);
            }
        }

        std::size_t removed_count = 0;
        std::vector<CandidateFile> surviving;
        surviving.reserve(candidates.size());

        // Phase 1: remove files older than max_age_days.
        const auto max_age = std::chrono::hours(24LL * static_cast<long long>(retention.max_age_days));
        for (const CandidateFile& item : candidates) {
            const bool expired =
                    retention.max_age_days > 0 && now > item.effective_time &&
                    (now - item.effective_time) > max_age;
            if (expired && try_remove_unlocked_log_file(item.path)) {
                ++removed_count;
            } else {
                surviving.push_back(item);
            }
        }

        // Phase 2: enforce max_files and max_total_bytes oldest-first, skipping locked files.
        std::sort(
                surviving.begin(),
                surviving.end(),
                [](const CandidateFile& a, const CandidateFile& b) {
                    if (a.effective_time != b.effective_time) {
                        return a.effective_time < b.effective_time;
                    }
                    return a.path < b.path;
                }
        );

        std::uint64_t total_bytes = 0;
        for (const CandidateFile& item : surviving) {
            total_bytes += item.size_bytes;
        }
        const std::size_t active_offset = norm_active.empty() ? 0U : 1U;
        std::size_t remaining_files = surviving.size() + active_offset;

        for (const CandidateFile& item : surviving) {
            const bool over_files = retention.max_files > 0 && remaining_files > retention.max_files;
            const bool over_bytes =
                    retention.max_total_bytes > 0 && total_bytes > retention.max_total_bytes;
            if (!over_files && !over_bytes) {
                break;
            }
            if (try_remove_unlocked_log_file(item.path)) {
                ++removed_count;
                --remaining_files;
                total_bytes = total_bytes >= item.size_bytes ? (total_bytes - item.size_bytes) : 0;
            }
        }

        // Phase 3: prune empty YYYY-MM-DD directories (never active dir or log_dir itself).
        for (const auto& dir : day_dirs) {
            if (!active_dir.empty() && dir == active_dir) {
                continue;
            }
            std::error_code dir_ec;
            if (std::filesystem::is_empty(dir, dir_ec) && !dir_ec) {
                std::filesystem::remove(dir, dir_ec);
            }
        }

        return removed_count;
    } catch (...) {
        return 0;
    }
}

BAAS_NAMESPACE_END
