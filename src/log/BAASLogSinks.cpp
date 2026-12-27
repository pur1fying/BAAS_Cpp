#include "BAASLogInternal.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <tuple>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <share.h>
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#ifdef __ANDROID__
#include <android/log.h>
#endif

#include "utils/BAASTextUtil.h"

BAAS_NAMESPACE_BEGIN

namespace {

#ifdef _WIN32
struct ScopedWinHandle {
    HANDLE h = INVALID_HANDLE_VALUE;
    explicit ScopedWinHandle(HANDLE handle) noexcept : h(handle) {}
    ~ScopedWinHandle() noexcept { if (valid()) { CloseHandle(h); } }
    ScopedWinHandle(const ScopedWinHandle&) = delete;
    ScopedWinHandle& operator=(const ScopedWinHandle&) = delete;
    [[nodiscard]] bool valid() const noexcept { return h != nullptr && h != INVALID_HANDLE_VALUE; }
};

bool is_win_reparse_point(const std::filesystem::path& path) noexcept
{
    const DWORD attrs = GetFileAttributesW(path.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
}
#else
struct ScopedPosixFd {
    int fd = -1;
    explicit ScopedPosixFd(int descriptor) noexcept : fd(descriptor) {}
    ~ScopedPosixFd() noexcept { if (fd >= 0) { ::close(fd); } }
    ScopedPosixFd(const ScopedPosixFd&) = delete;
    ScopedPosixFd& operator=(const ScopedPosixFd&) = delete;
    [[nodiscard]] bool valid() const noexcept { return fd >= 0; }
    int release() noexcept { const int prev = fd; fd = -1; return prev; }
};
#endif

bool is_symlink_or_reparse(const std::filesystem::path& path) noexcept
{
#ifdef _WIN32
    if (is_win_reparse_point(path)) {
        return true;
    }
#endif
    std::error_code ec;
    const auto st = std::filesystem::symlink_status(path, ec);
    return !ec && st.type() == std::filesystem::file_type::symlink;
}

bool has_reparse_or_symlink_in_chain(const std::filesystem::path& path) noexcept
{
    if (path.empty()) {
        return false;
    }
    try {
        std::error_code ec;
        std::filesystem::path cur = std::filesystem::absolute(path, ec);
        if (ec) {
            cur = path;
        }
        cur = cur.lexically_normal();
        const std::filesystem::path root = cur.root_path();
        while (!cur.empty() && cur != root) {
            if (is_symlink_or_reparse(cur)) {
                return true;
            }
            const std::filesystem::path parent = cur.parent_path();
            if (parent.empty() || parent == cur) {
                break;
            }
            cur = parent;
        }
    } catch (...) {
        return true;
    }
    return false;
}

bool paths_equal_platform(const std::filesystem::path& a, const std::filesystem::path& b) noexcept
{
#ifdef _WIN32
    return CompareStringOrdinal(
                   a.c_str(), static_cast<int>(a.native().size()),
                   b.c_str(), static_cast<int>(b.native().size()), TRUE) == CSTR_EQUAL;
#else
    return a == b;
#endif
}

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

std::time_t compute_next_local_midnight(const std::tm& local_tm) noexcept
{
    std::tm next_day{};
    next_day.tm_year = local_tm.tm_year;
    next_day.tm_mon = local_tm.tm_mon;
    next_day.tm_mday = local_tm.tm_mday + 1;
    next_day.tm_isdst = -1;
    return std::mktime(&next_day);
}

std::string sanitize_filename_token(std::string_view token)
{
    const std::string valid_utf8 = BAASTextUtil::sanitize_utf8(token);
    std::string out;
    out.reserve(valid_utf8.size());
    for (const char ch : valid_utf8) {
        const auto byte = static_cast<unsigned char>(ch);
        const bool bad = byte < 0x20u || ch == '<' || ch == '>' || ch == ':' || ch == '"' ||
                         ch == '/' || ch == '\\' || ch == '|' || ch == '?' || ch == '*';
        out.push_back(bad ? '_' : ch);
    }
    return out;
}

std::string format_day_folder(const std::tm& local_tm)
{
    std::array<char, 16> buf{};
    const int n = std::snprintf(
            buf.data(), buf.size(), "%04d-%02d-%02d",
            local_tm.tm_year + 1900, local_tm.tm_mon + 1, local_tm.tm_mday);
    return n > 0 ? std::string(buf.data(), static_cast<std::size_t>(n)) : std::string("1970-01-01");
}

std::string format_hms(const std::tm& local_tm)
{
    std::array<char, 16> buf{};
    const int n = std::snprintf(
            buf.data(), buf.size(), "%02d%02d%02d",
            local_tm.tm_hour, local_tm.tm_min, local_tm.tm_sec);
    return n > 0 ? std::string(buf.data(), static_cast<std::size_t>(n)) : std::string("000000");
}

BAASUniqueFile open_log_file_native(const std::filesystem::path& path, bool truncate) noexcept
{
#ifdef _WIN32
    // _SH_DENYWR permits live tailers while blocking peer writers/retention; "N" clears HANDLE_FLAG_INHERIT.
    return BAASUniqueFile(_wfsopen(path.c_str(), truncate ? L"wbN" : L"abN", _SH_DENYWR));
#else
    const int flags = O_WRONLY | O_CREAT | O_CLOEXEC | (truncate ? O_TRUNC : O_APPEND);
    ScopedPosixFd fd(::open(path.c_str(), flags, 0644));
    if (!fd.valid()) {
        return nullptr;
    }
    std::FILE* fp = ::fdopen(fd.fd, truncate ? "wb" : "ab");
    if (fp == nullptr) {
        return nullptr;
    }
    (void)fd.release();
    return BAASUniqueFile(fp);
#endif
}

std::filesystem::path rotated_path(const std::filesystem::path& base_path, std::size_t index)
{
    if (index == 0) {
        return base_path;
    }
    const auto stem = BAASTextUtil::path_to_utf8(base_path.stem());
    const auto ext = BAASTextUtil::path_to_utf8(base_path.extension());
    return base_path.parent_path() / BAASTextUtil::utf8_to_path(stem + "." + std::to_string(index) + ext);
}

bool is_all_digits(std::string_view sv) noexcept
{
    if (sv.empty()) {
        return false;
    }
    for (const char ch : sv) {
        if (ch < '0' || ch > '9') {
            return false;
        }
    }
    return true;
}

bool parse_day_folder_name(std::string_view name, std::chrono::system_clock::time_point& out_tp) noexcept
{
    if (name.size() != 10 || name[4] != '-' || name[7] != '-' ||
        !is_all_digits(name.substr(0, 4)) || !is_all_digits(name.substr(5, 2)) ||
        !is_all_digits(name.substr(8, 2))) {
        return false;
    }
    int year = 0;
    int month = 0;
    int day = 0;
    if (std::from_chars(name.data(), name.data() + 4, year).ec != std::errc{} ||
        std::from_chars(name.data() + 5, name.data() + 7, month).ec != std::errc{} ||
        std::from_chars(name.data() + 8, name.data() + 10, day).ec != std::errc{}) {
        return false;
    }
    static constexpr std::array<int, 12> kDays = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    const bool leap = ((year % 4 == 0) && (year % 100 != 0)) || (year % 400 == 0);
    const int max_day = (month < 1 || month > 12) ? 0
                                                  : (month == 2 && leap ? 29 : kDays[static_cast<std::size_t>(month - 1)]);
    if (year < 1970 || max_day == 0 || day < 1 || day > max_day) {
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
    if (tt == static_cast<std::time_t>(-1) ||
        tm_val.tm_year != year - 1900 || tm_val.tm_mon != month - 1 || tm_val.tm_mday != day) {
        return false;
    }
    out_tp = std::chrono::system_clock::from_time_t(tt);
    return true;
}

// Matches BAAS log filenames: <role>...-pid<N>[-r<M>][.<k>].(jsonl|log)
bool is_baas_log_filename(std::string_view filename) noexcept
{
    std::string_view stem;
    if (filename.ends_with(".jsonl")) {
        stem = filename.substr(0, filename.size() - 6);
    } else if (filename.ends_with(".log")) {
        stem = filename.substr(0, filename.size() - 4);
    } else {
        return false;
    }
    const std::size_t pid_pos = stem.rfind("-pid");
    if (pid_pos == std::string_view::npos || pid_pos == 0) {
        return false;
    }
    std::string_view tail = stem.substr(pid_pos + 4);
    if (const std::size_t dot = tail.rfind('.'); dot != std::string_view::npos) {
        if (!is_all_digits(tail.substr(dot + 1))) {
            return false;
        }
        tail = tail.substr(0, dot);
    }
    if (const std::size_t rpos = tail.rfind("-r");
        rpos != std::string_view::npos && is_all_digits(tail.substr(rpos + 2))) {
        tail = tail.substr(0, rpos);
    }
    return is_all_digits(tail);
}

bool try_remove_unlocked_log_file(const std::filesystem::path& path) noexcept
{
#ifdef _WIN32
    if (is_win_reparse_point(path)) {
        return false;
    }
    ScopedWinHandle handle(CreateFileW(
            path.c_str(), DELETE | FILE_READ_ATTRIBUTES, 0, nullptr,
            OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    if (!handle.valid()) {
        return false;
    }
    BY_HANDLE_FILE_INFORMATION info{};
    if (!GetFileInformationByHandle(handle.h, &info) ||
        (info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) != 0) {
        return false;
    }
    FILE_DISPOSITION_INFO disp{TRUE};
    return SetFileInformationByHandle(handle.h, FileDispositionInfo, &disp, sizeof(disp)) != FALSE;
#else
    ScopedPosixFd fd(::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC));
    struct stat st{};
    if (!fd.valid() || ::fstat(fd.fd, &st) != 0 || !S_ISREG(st.st_mode) ||
        ::flock(fd.fd, LOCK_EX | LOCK_NB) != 0) {
        return false;
    }
    std::error_code ec;
    const bool removed = std::filesystem::remove(path, ec) && !ec;
    (void)::flock(fd.fd, LOCK_UN);
    return removed;
#endif
}

std::chrono::system_clock::time_point file_time_to_system_clock(
        std::filesystem::file_time_type ftime
) noexcept
{
    return std::chrono::time_point_cast<std::chrono::system_clock::duration>(
            ftime - std::filesystem::file_time_type::clock::now() + std::chrono::system_clock::now()
    );
}

} // namespace

void BAASFileCloser::operator()(std::FILE* fp) const noexcept
{
    if (fp == nullptr) {
        return;
    }
    (void)std::fflush(fp);
#ifndef _WIN32
    (void)::flock(fileno(fp), LOCK_UN);
#endif
    (void)std::fclose(fp);
}

std::int64_t baas_current_pid() noexcept
{
#ifdef _WIN32
    return static_cast<std::int64_t>(GetCurrentProcessId());
#else
    return static_cast<std::int64_t>(::getpid());
#endif
}

#ifdef __ANDROID__
void baas_write_android_logcat(BAASLogLevel level, std::string_view formatted_line) noexcept
{
    static constexpr std::array<int, 6> kPrio = {
            ANDROID_LOG_VERBOSE, ANDROID_LOG_DEBUG, ANDROID_LOG_INFO,
            ANDROID_LOG_WARN, ANDROID_LOG_ERROR, ANDROID_LOG_FATAL
    };
    const auto idx = static_cast<std::size_t>(level);
    if (idx >= kPrio.size()) {
        return;
    }
    while (!formatted_line.empty() && (formatted_line.back() == '\n' || formatted_line.back() == '\r')) {
        formatted_line.remove_suffix(1);
    }
    constexpr std::size_t kMaxChunk = 3800U;
    std::array<char, kMaxChunk + 1> buf{};
    for (std::size_t offset = 0; offset < formatted_line.size();) {
        std::size_t len = std::min<std::size_t>(kMaxChunk, formatted_line.size() - offset);
        if (offset + len < formatted_line.size()) {
            std::size_t back = len;
            while (back > 0 && (static_cast<unsigned char>(formatted_line[offset + back]) & 0xC0u) == 0x80u) {
                --back;
            }
            if (back > 0) {
                len = back;
            }
        }
        std::memcpy(buf.data(), formatted_line.data() + offset, len);
        buf[len] = '\0';
        for (int attempt = 0; attempt < 3 && __android_log_write(kPrio[idx], "BAAS", buf.data()) == -EAGAIN; ++attempt) {
        }
        offset += len;
    }
}
#endif

bool baas_write_emergency_file(const std::filesystem::path& output_path, std::string_view content) noexcept
{
    if (output_path.empty()) {
        return false;
    }
    try {
        if (output_path.has_parent_path()) {
            const auto parent = output_path.parent_path();
            std::error_code ec;
            if (has_reparse_or_symlink_in_chain(parent)) {
                return false;
            }
            std::filesystem::create_directories(parent, ec);
            if (ec || has_reparse_or_symlink_in_chain(parent)) {
                return false;
            }
        }
        if (is_symlink_or_reparse(output_path)) {
            return false;
        }
#ifdef _WIN32
        ScopedWinHandle handle(CreateFileW(
                output_path.c_str(), GENERIC_WRITE | FILE_READ_ATTRIBUTES, FILE_SHARE_READ, nullptr,
                OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
        BY_HANDLE_FILE_INFORMATION info{};
        LARGE_INTEGER zero{};
        if (!handle.valid() || !GetFileInformationByHandle(handle.h, &info) ||
            (info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) != 0 ||
            !SetFilePointerEx(handle.h, zero, nullptr, FILE_BEGIN) || !SetEndOfFile(handle.h)) {
            return false;
        }
        for (std::size_t offset = 0; offset < content.size();) {
            const auto chunk = static_cast<DWORD>(std::min<std::size_t>(content.size() - offset, 1U << 20));
            DWORD written = 0;
            if (!WriteFile(handle.h, content.data() + offset, chunk, &written, nullptr) || written == 0) {
                return false;
            }
            offset += written;
        }
        return FlushFileBuffers(handle.h) != FALSE;
#else
        ScopedPosixFd fd(::open(output_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600));
        struct stat st{};
        if (!fd.valid() || ::fstat(fd.fd, &st) != 0 || !S_ISREG(st.st_mode)) {
            return false;
        }
        for (std::size_t offset = 0; offset < content.size();) {
            const ssize_t written = ::write(fd.fd, content.data() + offset, content.size() - offset);
            if (written > 0) {
                offset += static_cast<std::size_t>(written);
            } else if (written < 0 && errno == EINTR) {
                continue;
            } else {
                return false;
            }
        }
        return true;
#endif
    } catch (...) {
        return false;
    }
}

BAASDailyRotatingFileSink::BAASDailyRotatingFileSink(
        std::filesystem::path log_dir, std::string role, std::string config_id, std::int64_t pid,
        BAASLogFormat file_format, std::size_t max_file_size_bytes, std::size_t max_rotated_files,
        BAASLogRetentionConfig retention, bool sweep_on_rollover, BAASLogClockFn clock_fn
)
    : log_dir_(std::move(log_dir)),
      safe_role_(sanitize_filename_token(role.empty() ? std::string_view("app") : std::string_view(role))),
      safe_config_id_(sanitize_filename_token(config_id)),
      pid_(pid),
      ext_(file_format == BAASLogFormat::JSONL ? ".jsonl" : ".log"),
      max_file_size_bytes_(std::max<std::size_t>(max_file_size_bytes, 1024U)),
      max_rotated_files_(max_rotated_files),
      retention_(retention),
      sweep_on_rollover_(sweep_on_rollover),
      clock_fn_(std::move(clock_fn)),
      io_buffer_(64U * 1024U)
{
    open_for_time(clock_fn_ ? clock_fn_() : std::chrono::system_clock::now());
}

BAASDailyRotatingFileSink::~BAASDailyRotatingFileSink() noexcept
{
    file_.reset();
}

std::filesystem::path BAASDailyRotatingFileSink::current_file_path() const
{
    std::lock_guard<std::mutex> lock(path_mutex_);
    return current_path_;
}

void BAASDailyRotatingFileSink::set_current_path(const std::filesystem::path& path)
{
    std::lock_guard<std::mutex> lock(path_mutex_);
    current_path_ = path;
}

void BAASDailyRotatingFileSink::schedule_open_retry() noexcept
{
    set_current_path({});
    next_open_retry_ = std::chrono::steady_clock::now() + open_retry_backoff_;
    open_retry_backoff_ = std::min(open_retry_backoff_ * 2, std::chrono::milliseconds(5000));
}

std::string BAASDailyRotatingFileSink::build_stem(const std::tm& local_tm, std::uint64_t roll_seq) const
{
    std::string stem = safe_role_;
    if (!safe_config_id_.empty()) {
        stem += "-";
        stem += safe_config_id_;
    }
    stem += "-";
    stem += format_hms(local_tm);
    stem += "-pid";
    stem += std::to_string(pid_);
    if (roll_seq > 0) {
        stem += "-r";
        stem += std::to_string(roll_seq);
    }
    return stem;
}

void BAASDailyRotatingFileSink::configure_open_file() noexcept
{
    (void)std::setvbuf(file_.get(), io_buffer_.data(), _IOFBF, io_buffer_.size());
#ifndef _WIN32
    (void)::flock(fileno(file_.get()), LOCK_EX | LOCK_NB);
#endif
}

void BAASDailyRotatingFileSink::open_for_time(std::chrono::system_clock::time_point tp)
{
    const std::tm local_tm = to_local_tm(std::chrono::system_clock::to_time_t(tp));
    const std::filesystem::path day_dir = log_dir_ / BAASTextUtil::utf8_to_path(format_day_folder(local_tm));
    file_.reset();

    std::error_code ec;
    if (has_reparse_or_symlink_in_chain(log_dir_)) {
        schedule_open_retry();
        return;
    }
    std::filesystem::create_directories(day_dir, ec);
    if (ec || has_reparse_or_symlink_in_chain(day_dir)) {
        schedule_open_retry();
        return;
    }

    const std::filesystem::path candidate = day_dir / BAASTextUtil::utf8_to_path(build_stem(local_tm, 0) + ext_);
    if (is_symlink_or_reparse(candidate) || !(file_ = open_log_file_native(candidate, false))) {
        schedule_open_retry();
        return;
    }

    open_retry_backoff_ = std::chrono::milliseconds(250);
    next_open_retry_ = {};
    configure_open_file();

    active_base_path_ = candidate;
    roll_seq_ = 0;
    current_size_ = 0;
    std::error_code size_ec;
    if (std::filesystem::is_regular_file(active_base_path_, size_ec) && !size_ec) {
        const auto sz = std::filesystem::file_size(active_base_path_, size_ec);
        current_size_ = size_ec ? 0 : static_cast<std::size_t>(sz);
    }
    active_year_ = local_tm.tm_year;
    active_month_ = local_tm.tm_mon;
    active_day_ = local_tm.tm_mday;
    next_day_epoch_sec_ = compute_next_local_midnight(local_tm);
    set_current_path(active_base_path_);
}

void BAASDailyRotatingFileSink::rotate_size(std::chrono::system_clock::time_point tp)
{
    file_.reset();
    bool truncate_active = (max_rotated_files_ == 0);
    if (max_rotated_files_ > 0) {
        std::error_code ec;
        for (std::size_t i = max_rotated_files_; i > 1; --i) {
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
        const auto rot1 = rotated_path(active_base_path_, 1);
        std::filesystem::remove(rot1, ec);
        ec.clear();
        std::filesystem::rename(active_base_path_, rot1, ec);
        if (!ec) {
            truncate_active = true;
        } else {
            // Never truncate an un-rotated file (e.g. held by a live reader); roll to a suffixed file.
            const std::tm local_tm = to_local_tm(std::chrono::system_clock::to_time_t(tp));
            const auto next_base = active_base_path_.parent_path() /
                                   BAASTextUtil::utf8_to_path(build_stem(local_tm, ++roll_seq_) + ext_);
            file_ = open_log_file_native(next_base, false);
            if (file_) {
                active_base_path_ = next_base;
                configure_open_file();
                current_size_ = 0;
                set_current_path(active_base_path_);
                return;
            }
        }
    }

    file_ = open_log_file_native(active_base_path_, truncate_active);
    if (!file_ && truncate_active) {
        file_ = open_log_file_native(active_base_path_, false);
    }
    if (file_) {
        configure_open_file();
        if (truncate_active) {
            current_size_ = 0;
        }
        set_current_path(active_base_path_);
    } else {
        schedule_open_retry();
    }
}

void BAASDailyRotatingFileSink::write_line(std::chrono::system_clock::time_point tp, std::string_view formatted)
{
    if (!file_) {
        if (std::chrono::steady_clock::now() < next_open_retry_) {
            return;
        }
        open_for_time(tp);
        if (!file_) {
            return;
        }
    } else {
        const std::time_t tt = std::chrono::system_clock::to_time_t(tp);
        if (tt >= next_day_epoch_sec_) {
            const std::tm local_tm = to_local_tm(tt);
            if (std::tie(local_tm.tm_year, local_tm.tm_mon, local_tm.tm_mday) >
                std::tie(active_year_, active_month_, active_day_)) {
                open_for_time(tp);
                if (!file_) {
                    return;
                }
                if (sweep_on_rollover_) {
                    (void)baas_sweep_log_retention(log_dir_, retention_, clock_fn_, active_base_path_);
                }
            } else {
                next_day_epoch_sec_ = compute_next_local_midnight(local_tm);
            }
        }
    }

    if (current_size_ > 0 && current_size_ + formatted.size() > max_file_size_bytes_) {
        rotate_size(tp);
        if (!file_) {
            return;
        }
    }
    current_size_ += std::fwrite(formatted.data(), 1, formatted.size(), file_.get());
}

void BAASDailyRotatingFileSink::flush() noexcept
{
    if (file_) {
        (void)std::fflush(file_.get());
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
    stderr_handle_ = reinterpret_cast<std::intptr_t>(handle);
    if (handle != nullptr && handle != INVALID_HANDLE_VALUE && GetFileType(handle) == FILE_TYPE_PIPE) {
        is_pipe_ = true;
        DWORD mode = PIPE_WAIT;
        const bool got_state =
                GetNamedPipeHandleStateW(handle, &mode, nullptr, nullptr, nullptr, nullptr, 0) != FALSE;
        saved_pipe_mode_ = static_cast<std::uint32_t>(mode);
        if (!got_state || (mode & PIPE_NOWAIT) == 0) {
            DWORD nonblocking = (got_state ? mode : 0U) | PIPE_NOWAIT;
            restore_pipe_mode_ = SetNamedPipeHandleState(handle, &nonblocking, nullptr, nullptr) != FALSE;
            pipe_write_disabled_ = !restore_pipe_mode_;
        }
    }
#else
    (void)std::signal(SIGPIPE, SIG_IGN);
    stderr_fd_ = STDERR_FILENO;
    struct stat st{};
    if (::fstat(stderr_fd_, &st) == 0 && (S_ISFIFO(st.st_mode) || S_ISSOCK(st.st_mode))) {
        is_pipe_ = true;
        saved_fd_flags_ = ::fcntl(stderr_fd_, F_GETFL, 0);
        if (saved_fd_flags_ < 0) {
            pipe_write_disabled_ = true;
        } else if ((saved_fd_flags_ & O_NONBLOCK) == 0) {
            restore_fd_flags_ = (::fcntl(stderr_fd_, F_SETFL, saved_fd_flags_ | O_NONBLOCK) == 0);
            pipe_write_disabled_ = !restore_fd_flags_;
        }
        const long pipe_buf = ::fpathconf(stderr_fd_, _PC_PIPE_BUF);
        chunk_limit_ = pipe_buf > 0 ? std::min<std::size_t>(4096U, static_cast<std::size_t>(pipe_buf)) : 512U;
    }
#endif
}

BAASNonBlockingStderrSink::~BAASNonBlockingStderrSink() noexcept
{
#ifdef _WIN32
    if (restore_pipe_mode_) {
        HANDLE handle = reinterpret_cast<HANDLE>(stderr_handle_);
        if (handle != nullptr && handle != INVALID_HANDLE_VALUE) {
            DWORD mode = static_cast<DWORD>(saved_pipe_mode_);
            (void)SetNamedPipeHandleState(handle, &mode, nullptr, nullptr);
        }
    }
#else
    if (restore_fd_flags_ && saved_fd_flags_ >= 0) {
        (void)::fcntl(stderr_fd_, F_SETFL, saved_fd_flags_);
    }
#endif
}

std::size_t BAASNonBlockingStderrSink::write_nonblocking_chunk(
        const char* data,
        std::size_t len,
        bool& would_block
) noexcept
{
    would_block = false;
    if (pipe_write_disabled_) {
        would_block = true;
        return 0;
    }
    const std::size_t to_write = std::min<std::size_t>(len, chunk_limit_);
#ifdef _WIN32
    HANDLE handle = reinterpret_cast<HANDLE>(stderr_handle_);
    DWORD written = 0;
    if (handle == nullptr || handle == INVALID_HANDLE_VALUE ||
        !WriteFile(handle, data, static_cast<DWORD>(to_write), &written, nullptr)) {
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

bool BAASNonBlockingStderrSink::try_drain_pending() noexcept
{
    while (pending_offset_ < pending_line_.size()) {
        bool would_block = false;
        const std::size_t written = write_nonblocking_chunk(
                pending_line_.data() + pending_offset_,
                pending_line_.size() - pending_offset_,
                would_block);
        pending_offset_ += written;
        if (written == 0 || would_block) {
            return false;
        }
    }
    pending_line_.clear();
    pending_offset_ = 0;
    return true;
}

bool BAASNonBlockingStderrSink::try_write_line(std::string_view line) noexcept
{
    for (std::size_t offset = 0; offset < line.size();) {
        bool would_block = false;
        const std::size_t written = write_nonblocking_chunk(line.data() + offset, line.size() - offset, would_block);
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

void BAASNonBlockingStderrSink::maybe_emit_drop_warning(bool force_now) noexcept
{
    if (unreported_drops_ == 0 || !pending_line_.empty() || !ctx_) {
        return;
    }
    const auto now_steady = std::chrono::steady_clock::now();
    if (!force_now && has_warned_ && (now_steady - last_warn_time_) < std::chrono::seconds(5)) {
        return;
    }
    const auto now_sys = clock_fn_ ? clock_fn_() : std::chrono::system_clock::now();
    const std::string warn_line = baas_format_drop_warning_line(now_sys, *ctx_, format_, unreported_drops_);
    if (try_write_line(warn_line)) {
        unreported_drops_ = 0;
        last_warn_time_ = now_steady;
        has_warned_ = true;
    }
}

void BAASNonBlockingStderrSink::write_line(std::string_view line) noexcept
{
    if (!try_drain_pending()) {
        dropped_total_.fetch_add(1, std::memory_order_relaxed);
        ++unreported_drops_;
        return;
    }
    maybe_emit_drop_warning(false);
    if (!pending_line_.empty() || !try_write_line(line)) {
        dropped_total_.fetch_add(1, std::memory_order_relaxed);
        ++unreported_drops_;
    }
}

void BAASNonBlockingStderrSink::flush() noexcept
{
    if (try_drain_pending()) {
        maybe_emit_drop_warning(true);
    }
}

BAASRingBufferSink::BAASRingBufferSink(std::size_t capacity)
    : capacity_(std::max<std::size_t>(capacity, 1U))
{
    ring_.resize(capacity_);
}

void BAASRingBufferSink::push(const BAASLogRecord& record)
{
    std::lock_guard<std::mutex> lock(mutex_);
    std::size_t slot_idx = 0;
    if (count_ < capacity_) {
        slot_idx = (head_ + count_) % capacity_;
        ++count_;
    } else {
        slot_idx = head_;
        head_ = (head_ + 1) % capacity_;
    }
    BAASLogRecord& dst = ring_[slot_idx];
    dst.clamp_buffers();
    dst.seq = record.seq;
    dst.timestamp = record.timestamp;
    dst.level = record.level;
    dst.target_len = record.target_len;
    dst.event_len = record.event_len;
    dst.text_blob.assign(record.text_blob.data(), record.text_blob.size());
    dst.fields.assign(record.fields.begin(), record.fields.end());
    last_seq_ = record.seq;
}

bool BAASRingBufferSink::try_snapshot(
        std::vector<BAASLogRecord>& out_records,
        std::uint64_t& last_seq_out
) noexcept
{
    std::unique_lock<std::mutex> lock(mutex_, std::try_to_lock);
    if (!lock.owns_lock()) {
        return false;
    }
    try {
        out_records.clear();
        out_records.reserve(count_);
        for (std::size_t i = 0; i < count_; ++i) {
            out_records.push_back(ring_[(head_ + i) % capacity_]);
        }
        last_seq_out = last_seq_;
        return true;
    } catch (...) {
        return false;
    }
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
        if (has_reparse_or_symlink_in_chain(log_dir) || !std::filesystem::is_directory(log_dir, ec) || ec) {
            return 0;
        }
        const auto now = clock_fn ? clock_fn() : std::chrono::system_clock::now();
        const auto norm_active = active_file.empty() ? std::filesystem::path{} : active_file.lexically_normal();
        const auto active_dir = norm_active.empty() ? std::filesystem::path{} : norm_active.parent_path();

        struct CandidateFile {
            std::filesystem::path path;
            std::uint64_t size_bytes = 0;
            std::chrono::system_clock::time_point effective_time;
        };
        std::vector<CandidateFile> candidates;
        std::vector<std::filesystem::path> day_dirs;

        auto collect_file = [&](const std::filesystem::directory_entry& entry,
                                std::chrono::system_clock::time_point day_tp) {
            std::error_code item_ec;
            const auto raw_path = entry.path();
            if (is_symlink_or_reparse(raw_path) || entry.is_symlink(item_ec) || item_ec ||
                !entry.is_regular_file(item_ec) || item_ec) {
                return;
            }
            const auto p = raw_path.lexically_normal();
            if (!is_baas_log_filename(BAASTextUtil::path_to_utf8(p.filename())) ||
                (!norm_active.empty() && paths_equal_platform(p, norm_active))) {
                return;
            }
            const auto sz = entry.file_size(item_ec);
            if (item_ec) {
                return;
            }
            const auto ftime = entry.last_write_time(item_ec);
            auto eff_tp = item_ec ? now : file_time_to_system_clock(ftime);
            if (day_tp < eff_tp) {
                eff_tp = day_tp;
            }
            candidates.push_back(CandidateFile{p, static_cast<std::uint64_t>(sz), eff_tp});
        };

        const std::filesystem::directory_iterator dir_end;
        for (std::filesystem::directory_iterator dir_it(log_dir, ec); !ec && dir_it != dir_end; dir_it.increment(ec)) {
            const auto entry_path = dir_it->path();
            std::error_code entry_ec;
            if (is_symlink_or_reparse(entry_path) || dir_it->is_symlink(entry_ec) || entry_ec ||
                !dir_it->is_directory(entry_ec) || entry_ec) {
                continue;
            }
            std::chrono::system_clock::time_point day_tp{};
            if (!parse_day_folder_name(BAASTextUtil::path_to_utf8(entry_path.filename()), day_tp)) {
                continue;
            }
            day_dirs.push_back(entry_path.lexically_normal());
            std::error_code sub_ec;
            for (std::filesystem::directory_iterator sub_it(entry_path, sub_ec);
                 !sub_ec && sub_it != dir_end; sub_it.increment(sub_ec)) {
                collect_file(*sub_it, day_tp);
            }
        }

        std::size_t removed_count = 0;
        std::vector<CandidateFile> surviving;
        surviving.reserve(candidates.size());

        // Phase 1: remove files older than max_age_days.
        const auto max_age = std::chrono::hours(24LL * static_cast<long long>(retention.max_age_days));
        for (const CandidateFile& item : candidates) {
            const bool expired = retention.max_age_days > 0 && now > item.effective_time &&
                                 (now - item.effective_time) > max_age;
            if (expired && try_remove_unlocked_log_file(item.path)) {
                ++removed_count;
            } else {
                surviving.push_back(item);
            }
        }

        // Phase 2: enforce max_files and max_total_bytes oldest-first, skipping locked files.
        std::sort(surviving.begin(), surviving.end(), [](const CandidateFile& a, const CandidateFile& b) {
            return a.effective_time != b.effective_time ? a.effective_time < b.effective_time : a.path < b.path;
        });
        std::uint64_t total_bytes = 0;
        for (const CandidateFile& item : surviving) {
            total_bytes += item.size_bytes;
        }
        std::size_t remaining_files = surviving.size() + (norm_active.empty() ? 0U : 1U);
        for (const CandidateFile& item : surviving) {
            const bool over_files = retention.max_files > 0 && remaining_files > retention.max_files;
            const bool over_bytes = retention.max_total_bytes > 0 && total_bytes > retention.max_total_bytes;
            if (!over_files && !over_bytes) {
                break;
            }
            if (try_remove_unlocked_log_file(item.path)) {
                ++removed_count;
                --remaining_files;
                total_bytes = total_bytes >= item.size_bytes ? (total_bytes - item.size_bytes) : 0;
            }
        }

        // Phase 3: prune empty YYYY-MM-DD directories (never active dir, symlinks, or log_dir itself).
        for (const auto& dir : day_dirs) {
            if ((!active_dir.empty() && paths_equal_platform(dir, active_dir)) || is_symlink_or_reparse(dir)) {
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
