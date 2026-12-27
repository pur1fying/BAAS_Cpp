#include "log/BAASLogSystem.h"
#include "log/BAASLogTypes.h"
#include "log/BAASModuleLogger.h"

#if defined(SPDLOG_VERSION) || defined(SPDLOG_H)
#error "BAAS::Logging public headers must not leak <spdlog/*>!"
#endif
#if defined(SIMDUTF_H)
#error "BAAS::Logging public headers must not leak <simdutf.h>!"
#endif
#if defined(OPENCV_ALL_HPP) || defined(OPENCV_CORE_HPP) || defined(CV_VERSION)
#error "BAAS::Logging public headers must not leak OpenCV!"
#endif
#if defined(NLOHMANN_JSON_VERSION_MAJOR)
#error "BAAS::Logging public headers must not leak <nlohmann/json.hpp>!"
#endif

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <random>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

#include "utils/BAASTextUtil.h"

namespace baas_test {
void verify_win32_macro_pollution_immunity();
} // namespace baas_test

namespace {

const auto kStaticPreInitLog = baas::baas_get_logger("static.preinit");

void require(
        bool condition,
        const std::string& message,
        const char* file,
        int line
)
{
    if (!condition) {
        throw std::runtime_error(
                std::string(file) + ":" + std::to_string(line) + " assertion failed: " + message
        );
    }
}

#define REQUIRE(cond, msg) require((cond), (msg), __FILE__, __LINE__)

class ScopedTempDir {
public:
    explicit ScopedTempDir(const std::string& prefix)
    {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        std::random_device rd;
        path_ = std::filesystem::temp_directory_path() /
                (prefix + "_" + std::to_string(stamp) + "_" + std::to_string(rd()));
        std::filesystem::create_directories(path_);
    }

    ~ScopedTempDir()
    {
        std::error_code ec;
        std::filesystem::remove_all(path_, ec);
    }

    ScopedTempDir(const ScopedTempDir&) = delete;
    ScopedTempDir& operator=(const ScopedTempDir&) = delete;

    [[nodiscard]] const std::filesystem::path& path() const noexcept
    {
        return path_;
    }

private:
    std::filesystem::path path_;
};

class ScopedCurrentPath {
public:
    explicit ScopedCurrentPath(const std::filesystem::path& next)
        : prev_(std::filesystem::current_path())
    {
        std::filesystem::current_path(next);
    }

    ~ScopedCurrentPath()
    {
        std::error_code ec;
        std::filesystem::current_path(prev_, ec);
    }

    ScopedCurrentPath(const ScopedCurrentPath&) = delete;
    ScopedCurrentPath& operator=(const ScopedCurrentPath&) = delete;

private:
    std::filesystem::path prev_;
};

class ScopedEnvVar {
public:
    ScopedEnvVar(
            const char* name,
            const char* value
    )
        : name_(name)
    {
#ifdef _WIN32
        char* old = nullptr;
        std::size_t len = 0;
        if (_dupenv_s(&old, &len, name) == 0 && old != nullptr) {
            had_prev_ = true;
            prev_ = old;
            std::free(old);
        }
        _putenv_s(name, value != nullptr ? value : "");
#else
        const char* old = std::getenv(name);
        if (old != nullptr) {
            had_prev_ = true;
            prev_ = old;
        }
        if (value != nullptr) {
            ::setenv(name, value, 1);
        } else {
            ::unsetenv(name);
        }
#endif
    }

    ~ScopedEnvVar()
    {
#ifdef _WIN32
        if (had_prev_) {
            _putenv_s(name_.c_str(), prev_.c_str());
        } else {
            _putenv_s(name_.c_str(), "");
        }
#else
        if (had_prev_) {
            ::setenv(name_.c_str(), prev_.c_str(), 1);
        } else {
            ::unsetenv(name_.c_str());
        }
#endif
    }

    ScopedEnvVar(const ScopedEnvVar&) = delete;
    ScopedEnvVar& operator=(const ScopedEnvVar&) = delete;

private:
    std::string name_;
    std::string prev_;
    bool had_prev_ = false;
};

class ScopedStderrPipe {
public:
    ScopedStderrPipe()
    {
#ifdef _WIN32
        prev_handle_ = GetStdHandle(STD_ERROR_HANDLE);
        REQUIRE(CreatePipe(&read_handle_, &write_handle_, nullptr, 4096) != 0,
                "CreatePipe for stderr redirect failed");
        REQUIRE(SetStdHandle(STD_ERROR_HANDLE, write_handle_) != 0,
                "SetStdHandle(STD_ERROR_HANDLE) failed");
#else
        prev_fd_ = ::dup(STDERR_FILENO);
        int fds[2] = {-1, -1};
        REQUIRE(::pipe(fds) == 0, "pipe() for stderr redirect failed");
        read_fd_ = fds[0];
        write_fd_ = fds[1];
        REQUIRE(::dup2(write_fd_, STDERR_FILENO) >= 0, "dup2(STDERR_FILENO) failed");
#endif
    }

    ~ScopedStderrPipe()
    {
        restore_and_close_write();
        close_read();
    }

    void restore_and_close_write()
    {
        if (restored_) {
            return;
        }
        restored_ = true;
#ifdef _WIN32
        SetStdHandle(STD_ERROR_HANDLE, prev_handle_);
        if (write_handle_ != INVALID_HANDLE_VALUE) {
            CloseHandle(write_handle_);
            write_handle_ = INVALID_HANDLE_VALUE;
        }
#else
        if (prev_fd_ >= 0) {
            (void)::dup2(prev_fd_, STDERR_FILENO);
            ::close(prev_fd_);
            prev_fd_ = -1;
        }
        if (write_fd_ >= 0) {
            ::close(write_fd_);
            write_fd_ = -1;
        }
#endif
    }

    std::string drain_available_now()
    {
        std::string out;
#ifdef _WIN32
        for (;;) {
            DWORD avail = 0;
            if (!PeekNamedPipe(read_handle_, nullptr, 0, nullptr, &avail, nullptr) || avail == 0) {
                break;
            }
            char buf[4096];
            DWORD got = 0;
            const DWORD to_read = avail < sizeof(buf) ? avail : static_cast<DWORD>(sizeof(buf));
            if (!ReadFile(read_handle_, buf, to_read, &got, nullptr) || got == 0) {
                break;
            }
            out.append(buf, got);
        }
#else
        const int flags = ::fcntl(read_fd_, F_GETFL, 0);
        (void)::fcntl(read_fd_, F_SETFL, flags | O_NONBLOCK);
        char buf[4096];
        for (;;) {
            const ssize_t n = ::read(read_fd_, buf, sizeof(buf));
            if (n > 0) {
                out.append(buf, static_cast<std::size_t>(n));
            } else {
                break;
            }
        }
        (void)::fcntl(read_fd_, F_SETFL, flags);
#endif
        return out;
    }

    std::string read_all_after_close_write()
    {
        restore_and_close_write();
        std::string out;
#ifdef _WIN32
        char buf[4096];
        DWORD got = 0;
        while (ReadFile(read_handle_, buf, sizeof(buf), &got, nullptr) && got > 0) {
            out.append(buf, got);
        }
#else
        char buf[4096];
        for (;;) {
            const ssize_t n = ::read(read_fd_, buf, sizeof(buf));
            if (n > 0) {
                out.append(buf, static_cast<std::size_t>(n));
            } else {
                break;
            }
        }
#endif
        return out;
    }

private:
    void close_read()
    {
#ifdef _WIN32
        if (read_handle_ != INVALID_HANDLE_VALUE) {
            CloseHandle(read_handle_);
            read_handle_ = INVALID_HANDLE_VALUE;
        }
#else
        if (read_fd_ >= 0) {
            ::close(read_fd_);
            read_fd_ = -1;
        }
#endif
    }

    bool restored_ = false;
#ifdef _WIN32
    HANDLE prev_handle_ = INVALID_HANDLE_VALUE;
    HANDLE read_handle_ = INVALID_HANDLE_VALUE;
    HANDLE write_handle_ = INVALID_HANDLE_VALUE;
#else
    int prev_fd_ = -1;
    int read_fd_ = -1;
    int write_fd_ = -1;
#endif
};

std::vector<std::string> read_lines(const std::filesystem::path& path)
{
    std::ifstream in(path, std::ios::binary);
    REQUIRE(in.is_open(), "Failed to open file: " + baas::BAASTextUtil::path_to_utf8(path));
    std::vector<std::string> lines;
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (!line.empty()) {
            lines.push_back(std::move(line));
        }
    }
    return lines;
}

std::chrono::system_clock::time_point make_local_time(
        int year,
        int month,
        int day,
        int hour,
        int minute,
        int second
)
{
    std::tm tm_val{};
    tm_val.tm_year = year - 1900;
    tm_val.tm_mon = month - 1;
    tm_val.tm_mday = day;
    tm_val.tm_hour = hour;
    tm_val.tm_min = minute;
    tm_val.tm_sec = second;
    tm_val.tm_isdst = -1;
    return std::chrono::system_clock::from_time_t(std::mktime(&tm_val));
}

void test_lazy_init_zero_cwd_and_safe_noop()
{
    ScopedTempDir tmp("baas_log_lazy_cwd");
    ScopedCurrentPath cwd(tmp.path());

    // Before init(): all calls are safe no-ops with zero argument evaluation and zero CWD creation.
    std::atomic<int> evals{0};
    auto bump = [&]() -> int { return evals.fetch_add(1) + 1; };

    BAAS_LOG_INFO(kStaticPreInitLog, "before.init", "n", bump());
    BAAS_LOG_ERROR(kStaticPreInitLog, "before.init.err", "n", bump());
    BAAS_LOG_THROTTLED(kStaticPreInitLog, 1000, ERROR, "before.init.throttled", "n", bump());
    baas::BAASModuleLogger default_logger;
    BAAS_LOG_CRIT(default_logger, "default.logger", "n", bump());
    baas::BAASLogSystem::flush();
    REQUIRE(!baas::BAASLogSystem::emergency_flush_to(tmp.path() / "never.jsonl"),
            "emergency_flush_to must return false before init");
    REQUIRE(evals.load() == 0, "Disabled pre-init logging must never evaluate arguments");
    REQUIRE(std::filesystem::is_empty(tmp.path()), "Pre-init logging must create zero CWD files");

    // NULL_SINK mode creates zero files or directories in CWD.
    {
        baas::BAASLogConfig cfg;
        cfg.mode = baas::BAASLogMode::NULL_SINK;
        cfg.default_level = baas::BAASLogLevel::INFO;
        baas::BAASLogSystemGuard guard(cfg);
        BAAS_LOG_INFO(kStaticPreInitLog, "null.sink.event", "k", 1);
        baas::BAASLogSystem::flush();
    }
    REQUIRE(std::filesystem::is_empty(tmp.path()), "NULL_SINK mode must create zero CWD files");

    // After shutdown(): safe no-op and zero argument evaluation.
    BAAS_LOG_CRIT(kStaticPreInitLog, "after.shutdown", "n", bump());
    REQUIRE(evals.load() == 0, "Post-shutdown logging must short-circuit without evaluating arguments");
}

void test_disabled_level_short_circuit_and_dynamic_filters()
{
    ScopedTempDir tmp("baas_log_filter");
    baas::BAASLogConfig cfg;
    cfg.mode = baas::BAASLogMode::FILE_ONLY;
    cfg.log_dir = tmp.path();
    cfg.default_level = baas::BAASLogLevel::WARN;

    baas::BAASLogSystemGuard guard(cfg);

    const auto updater_log = baas::baas_get_logger("autofight.updater.cost");
    const auto sibling_log = baas::baas_get_logger("autofight.updater2");
    const auto ocr_log = baas::baas_get_logger("ocr.server");

    std::atomic<int> side_effects{0};
    auto expensive = [&]() -> int { return side_effects.fetch_add(1) + 1; };

    BAAS_LOG_TRACE(updater_log, "t", "v", expensive());
    BAAS_LOG_DEBUG(updater_log, "d", "v", expensive());
    BAAS_LOG_INFO(updater_log, "i", "v", expensive());
    BAAS_LOG_THROTTLED(updater_log, 1000, INFO, "ti", "v", expensive());
    REQUIRE(side_effects.load() == 0,
            "Disabled log levels must short-circuit with side-effect counter == 0");

    BAAS_LOG_WARN(updater_log, "w", "v", expensive());
    REQUIRE(side_effects.load() == 1, "Enabled WARN level must evaluate arguments exactly once");

    // Dynamic prefix filter enables TRACE only on "autofight.updater" and its dotted children.
    baas::BAASLogSystem::set_level_filter("autofight.updater", baas::BAASLogLevel::TRACE);
    BAAS_LOG_TRACE(updater_log, "t_enabled", "v", expensive());
    REQUIRE(side_effects.load() == 2, "Matching prefix target must accept TRACE immediately");

    BAAS_LOG_INFO(sibling_log, "sibling_disabled", "v", expensive());
    BAAS_LOG_INFO(ocr_log, "ocr_disabled", "v", expensive());
    REQUIRE(side_effects.load() == 2,
            "Prefix filter must be segment-aware and not match autofight.updater2 or ocr.server");
}

void test_style_a_all_types_escaping_unicode_paths_and_layout()
{
    ScopedTempDir tmp("baas_log_types");
    const std::filesystem::path unicode_log_dir = tmp.path() / baas::BAASTextUtil::utf8_to_path("日志_测试🚀");

    baas::BAASLogConfig cfg;
    cfg.mode = baas::BAASLogMode::FILE_ONLY;
    cfg.log_dir = unicode_log_dir;
    cfg.default_level = baas::BAASLogLevel::TRACE;
    cfg.role = "fight";
    cfg.config_id = "cfg01";
    cfg.run_id = "run_alpha";
    cfg.clock_fn = []() { return make_local_time(2026, 12, 27, 14, 25, 36); };

    std::filesystem::path active_file;
    {
        baas::BAASLogSystemGuard guard(cfg);
        active_file = baas::BAASLogSystem::current_log_file();

        const auto log = baas::baas_get_logger("autofight.updater.cost");
        const std::filesystem::path sample_path =
                unicode_log_dir / baas::BAASTextUtil::utf8_to_path("轴文件_测试🚀.json");
        const std::string_view sv = "quote\"slash\\nl\ntab\tctrl\x01";
        const char* null_cstr = nullptr;
        const std::string bad_utf8 = std::string("bad_\xFF\xFE_tail");

        BAAS_LOG_INFO(
                log,
                "ocr.infer_done",
                "i64", static_cast<std::int64_t>(-9000000000000LL),
                "u64", static_cast<std::uint64_t>(18000000000000000000ULL),
                "dbl", 3.25,
                "nan_val", std::numeric_limits<double>::quiet_NaN(),
                "b_true", true,
                "b_false", false,
                "sv", sv,
                "null_s", null_cstr,
                "path", sample_path,
                "bad", bad_utf8
        );
        BAAS_LOG_INFO(log, "no_fields_event");
        baas::BAASLogSystem::flush();
    }

    // Verify YYYY-MM-DD/<role>-<config_id>-<HHMMSS>-pid<PID>.jsonl layout.
    const std::string day_name = baas::BAASTextUtil::path_to_utf8(active_file.parent_path().filename());
    const std::string file_name = baas::BAASTextUtil::path_to_utf8(active_file.filename());
    REQUIRE(day_name == "2026-12-27", "Daily folder name must be YYYY-MM-DD");
    REQUIRE(file_name.starts_with("fight-cfg01-142536-pid") && file_name.ends_with(".jsonl"),
            "Log filename must follow <role>-<config_id>-<HHMMSS>-pid<PID>.jsonl");

    const auto lines = read_lines(active_file);
    REQUIRE(lines.size() == 2, "Expected exactly 2 JSONL lines");

    const auto row = nlohmann::json::parse(lines[0]);
    REQUIRE(row.at("source") == "baas_cpp", "JSONL must include source=baas_cpp");
    REQUIRE(row.at("level") == "info", "level mismatch");
    REQUIRE(row.at("role") == "fight", "role mismatch");
    REQUIRE(row.at("config_id") == "cfg01", "config_id mismatch");
    REQUIRE(row.at("run_id") == "run_alpha", "run_id mismatch");
    REQUIRE(row.at("target") == "autofight.updater.cost", "target mismatch");
    REQUIRE(row.at("event") == "ocr.infer_done", "event mismatch");
    REQUIRE(row.at("pid").get<std::int64_t>() > 0, "pid must be positive");
    REQUIRE(row.at("ts").get<std::string>().ends_with("Z"), "ts must be UTC ISO-8601");

    const auto& fields = row.at("fields");
    REQUIRE(fields.at("i64").get<std::int64_t>() == -9000000000000LL, "int64 mismatch");
    REQUIRE(fields.at("u64").get<std::uint64_t>() == 18000000000000000000ULL, "uint64 mismatch");
    REQUIRE(std::abs(fields.at("dbl").get<double>() - 3.25) < 1e-9, "double mismatch");
    REQUIRE(fields.at("nan_val").is_null(), "NaN must serialize as JSON null");
    REQUIRE(fields.at("b_true").get<bool>() == true && fields.at("b_false").get<bool>() == false,
            "bool mismatch");
    REQUIRE(fields.at("sv").get<std::string>() == "quote\"slash\\nl\ntab\tctrl\x01",
            "JSON string escaping roundtrip mismatch");
    REQUIRE(fields.at("null_s") == "(null)", "nullptr char* must serialize as (null)");
    REQUIRE(fields.at("path").get<std::string>().find("轴文件_测试🚀.json") != std::string::npos,
            "std::filesystem::path must serialize as UTF-8");
    REQUIRE(fields.at("bad").get<std::string>() == "bad_\xEF\xBF\xBD\xEF\xBF\xBD_tail",
            "Invalid UTF-8 bytes must be sanitized to U+FFFD");

    const auto row2 = nlohmann::json::parse(lines[1]);
    REQUIRE(row2.at("event") == "no_fields_event" && row2.at("fields").empty(),
            "Zero-field event must serialize cleanly with empty fields object");
}

void test_bound_context_and_throttling()
{
    ScopedTempDir tmp("baas_log_with_throttle");
    baas::BAASLogConfig cfg;
    cfg.mode = baas::BAASLogMode::FILE_ONLY;
    cfg.log_dir = tmp.path();
    cfg.default_level = baas::BAASLogLevel::INFO;

    std::filesystem::path active_file;
    {
        baas::BAASLogSystemGuard guard(cfg);
        active_file = baas::BAASLogSystem::current_log_file();
        const auto base_log = baas::baas_get_logger("autofight.core");
        const auto run_log = base_log.with("workflow", "boss_binah", "run_id", 77).with("phase", 2);

        BAAS_LOG_INFO(run_log, "state.enter", "state", "open_ex");
        BAAS_LOG_INFO(base_log, "base.only", "ok", true);

        std::atomic<int> throttle_evals{0};
        auto arg_eval = [&]() -> int { return throttle_evals.fetch_add(1) + 1; };
        auto emit_throttled = [&]() {
            BAAS_LOG_THROTTLED(base_log, 40, WARN, "ocr.timeout", "call", arg_eval());
        };
        for (int i = 0; i < 10; ++i) {
            emit_throttled();
        }
        REQUIRE(throttle_evals.load() == 1, "Suppressed throttled calls must not evaluate arguments");

        std::this_thread::sleep_for(std::chrono::milliseconds(60));
        emit_throttled();
        REQUIRE(throttle_evals.load() == 2, "Post-interval throttled call must emit");

        baas::BAASLogSystem::flush();
    }

    const auto lines = read_lines(active_file);
    REQUIRE(lines.size() == 4, "Expected 4 lines (bound, base, throttle#1, throttle#2)");

    const auto r0 = nlohmann::json::parse(lines[0]);
    REQUIRE(r0.at("fields").at("workflow") == "boss_binah" &&
                    r0.at("fields").at("run_id") == 77 &&
                    r0.at("fields").at("phase") == 2 &&
                    r0.at("fields").at("state") == "open_ex",
            "with() must attach chained bound context fields");

    const auto r1 = nlohmann::json::parse(lines[1]);
    REQUIRE(!r1.at("fields").contains("workflow"), "with() must not mutate parent logger");

    const auto r2 = nlohmann::json::parse(lines[2]);
    REQUIRE(r2.at("event") == "ocr.timeout" && !r2.at("fields").contains("suppressed"),
            "First throttled emit must not report suppressed count");

    const auto r3 = nlohmann::json::parse(lines[3]);
    REQUIRE(r3.at("event") == "ocr.timeout" && r3.at("fields").at("suppressed").get<int>() == 9,
            "Next throttled emit must report exact suppressed count (9)");
}

void test_high_concurrency_8x5000_zero_loss()
{
    ScopedTempDir tmp("baas_log_mt");
    baas::BAASLogConfig cfg;
    cfg.mode = baas::BAASLogMode::FILE_ONLY;
    cfg.log_dir = tmp.path();
    cfg.default_level = baas::BAASLogLevel::INFO;
    cfg.async_queue_size = 65536;
    cfg.overflow_policy = baas::BAASLogOverflowPolicy::OVERRUN_OLDEST;
    cfg.max_file_size_bytes = 64U * 1024U * 1024U;

    constexpr int kThreads = 8;
    constexpr int kPerThread = 5000;
    std::filesystem::path active_file;

    {
        baas::BAASLogSystemGuard guard(cfg);
        active_file = baas::BAASLogSystem::current_log_file();
        const auto log = baas::baas_get_logger("bench.mt");

        std::vector<std::thread> workers;
        workers.reserve(kThreads);
        for (int t = 0; t < kThreads; ++t) {
            workers.emplace_back([&, t]() {
                for (int i = 0; i < kPerThread; ++i) {
                    BAAS_LOG_INFO(log, "mt.item", "tid", t, "seq", i);
                }
            });
        }
        for (auto& w : workers) {
            w.join();
        }
        baas::BAASLogSystem::flush();
        REQUIRE(baas::BAASLogSystem::queue_overrun_count() == 0,
                "Queue must have zero overruns during 8x5000 test");
    }

    const auto lines = read_lines(active_file);
    REQUIRE(lines.size() == static_cast<std::size_t>(kThreads * kPerThread),
            "Expected all 40,000 concurrent lines with zero loss");

    std::vector<std::vector<std::uint8_t>> seen(
            kThreads, std::vector<std::uint8_t>(kPerThread, 0)
    );
    for (const std::string& line : lines) {
        const auto row = nlohmann::json::parse(line);
        const int tid = row.at("fields").at("tid").get<int>();
        const int seq = row.at("fields").at("seq").get<int>();
        REQUIRE(tid >= 0 && tid < kThreads && seq >= 0 && seq < kPerThread, "tid/seq out of bounds");
        REQUIRE(seen[static_cast<std::size_t>(tid)][static_cast<std::size_t>(seq)] == 0,
                "Duplicate (tid, seq) entry detected");
        seen[static_cast<std::size_t>(tid)][static_cast<std::size_t>(seq)] = 1;
    }
}

void test_midnight_rollover_and_size_rotation()
{
    ScopedTempDir tmp("baas_log_rollover");
    std::atomic<std::int64_t> fake_epoch_sec{
            std::chrono::system_clock::to_time_t(make_local_time(2026, 12, 27, 23, 59, 58))
    };

    baas::BAASLogConfig cfg;
    cfg.mode = baas::BAASLogMode::FILE_ONLY;
    cfg.log_dir = tmp.path();
    cfg.default_level = baas::BAASLogLevel::INFO;
    cfg.role = "ocr";
    cfg.max_file_size_bytes = 1024;
    cfg.max_rotated_files = 2;
    cfg.clock_fn = [&]() {
        return std::chrono::system_clock::from_time_t(static_cast<std::time_t>(fake_epoch_sec.load()));
    };

    std::filesystem::path day1_file;
    std::filesystem::path day2_file;
    {
        baas::BAASLogSystemGuard guard(cfg);
        const auto log = baas::baas_get_logger("rollover");

        day1_file = baas::BAASLogSystem::current_log_file();
        BAAS_LOG_INFO(log, "before_midnight", "day", 1);
        baas::BAASLogSystem::flush();

        fake_epoch_sec.store(
                std::chrono::system_clock::to_time_t(make_local_time(2026, 12, 28, 0, 0, 2))
        );
        BAAS_LOG_INFO(log, "after_midnight", "day", 2);
        baas::BAASLogSystem::flush();
        day2_file = baas::BAASLogSystem::current_log_file();

        // Trigger size rotation inside day 2.
        const std::string pad(200, 'x');
        for (int i = 0; i < 20; ++i) {
            BAAS_LOG_INFO(log, "rotate.msg", "i", i, "pad", pad);
        }
        baas::BAASLogSystem::flush();
    }

    REQUIRE(baas::BAASTextUtil::path_to_utf8(day1_file.parent_path().filename()) == "2026-12-27",
            "Day 1 log must be under 2026-12-27");
    REQUIRE(baas::BAASTextUtil::path_to_utf8(day2_file.parent_path().filename()) == "2026-12-28",
            "Day 2 log must roll over automatically into 2026-12-28");

    const auto day1_lines = read_lines(day1_file);
    REQUIRE(day1_lines.size() == 1 &&
                    nlohmann::json::parse(day1_lines[0]).at("event") == "before_midnight",
            "Day 1 file must contain before_midnight event");

    const auto stem = baas::BAASTextUtil::path_to_utf8(day2_file.stem());
    const auto rot1 = day2_file.parent_path() / baas::BAASTextUtil::utf8_to_path(stem + ".1.jsonl");
    const auto rot2 = day2_file.parent_path() / baas::BAASTextUtil::utf8_to_path(stem + ".2.jsonl");
    const auto rot3 = day2_file.parent_path() / baas::BAASTextUtil::utf8_to_path(stem + ".3.jsonl");
    REQUIRE(std::filesystem::is_regular_file(rot1) && std::filesystem::is_regular_file(rot2),
            "Size rotation must produce .1.jsonl and .2.jsonl");
    REQUIRE(!std::filesystem::exists(rot3),
            "Size rotation must cap rotated files at max_rotated_files=2");
}

void test_retention_skips_locked_files()
{
    ScopedTempDir tmp("baas_log_retention");
    const auto old_unlocked_dir = tmp.path() / "2020-01-01";
    const auto old_locked_dir = tmp.path() / "2020-01-02";
    const auto recent_dir = tmp.path() / "2026-12-27";
    std::filesystem::create_directories(old_unlocked_dir);
    std::filesystem::create_directories(old_locked_dir);
    std::filesystem::create_directories(recent_dir);

    auto write_dummy = [](const std::filesystem::path& p, std::size_t bytes) {
        std::ofstream out(p, std::ios::binary);
        out << std::string(bytes, 'A');
    };

    const auto old_unlocked = old_unlocked_dir / "old_free.jsonl";
    const auto old_locked = old_locked_dir / "old_locked.jsonl";
    const auto recent_1 = recent_dir / "r1.jsonl";
    const auto recent_2 = recent_dir / "r2.jsonl";
    const auto recent_3 = recent_dir / "r3.jsonl";
    write_dummy(old_unlocked, 128);
    write_dummy(old_locked, 128);
    write_dummy(recent_1, 128);
    write_dummy(recent_2, 128);
    write_dummy(recent_3, 128);

    // Hold an exclusive OS lock on old_locked so retention MUST skip it safely.
#ifdef _WIN32
    HANDLE lock_handle = CreateFileW(
            old_locked.c_str(),
            GENERIC_READ | GENERIC_WRITE,
            0,
            nullptr,
            OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL,
            nullptr
    );
    REQUIRE(lock_handle != INVALID_HANDLE_VALUE, "Failed to lock test file on Win32");
#else
    const int lock_fd = ::open(old_locked.c_str(), O_RDWR);
    REQUIRE(lock_fd >= 0 && ::flock(lock_fd, LOCK_EX | LOCK_NB) == 0,
            "Failed to flock test file on POSIX");
#endif

    baas::BAASLogRetentionConfig ret;
    ret.max_age_days = 7;
    ret.max_files = 2;
    ret.max_total_bytes = 1024 * 1024;
    const auto clock_now = []() { return make_local_time(2026, 12, 27, 12, 0, 0); };

    const std::size_t removed = baas::BAASLogSystem::sweep_retention(tmp.path(), ret, clock_now);

#ifdef _WIN32
    CloseHandle(lock_handle);
#else
    (void)::flock(lock_fd, LOCK_UN);
    ::close(lock_fd);
#endif

    REQUIRE(removed >= 2, "Retention must delete expired unlocked file and excess recent file");
    REQUIRE(!std::filesystem::exists(old_unlocked), "Expired unlocked file must be deleted");
    REQUIRE(!std::filesystem::exists(old_unlocked_dir), "Empty expired day directory must be pruned");
    REQUIRE(std::filesystem::exists(old_locked), "Locked in-use file MUST be skipped by retention");
}

void test_nonblocking_stderr_full_pipe_and_file_only_zero_stderr()
{
    ScopedTempDir tmp("baas_log_stderr");

    // 1. FILE_ONLY mode writes strictly 0 bytes to stderr.
    {
        ScopedStderrPipe pipe_guard;
        baas::BAASLogConfig cfg;
        cfg.mode = baas::BAASLogMode::FILE_ONLY;
        cfg.log_dir = tmp.path();
        cfg.default_level = baas::BAASLogLevel::INFO;
        {
            baas::BAASLogSystemGuard guard(cfg);
            const auto log = baas::baas_get_logger("file.only");
            for (int i = 0; i < 20; ++i) {
                BAAS_LOG_INFO(log, "quiet.stderr", "i", i);
            }
            baas::BAASLogSystem::flush();
        }
        const std::string stderr_bytes = pipe_guard.read_all_after_close_write();
        REQUIRE(stderr_bytes.empty(), "FILE_ONLY mode must write strictly 0 bytes to stderr");
    }

    // 2. STDERR_ONLY on a full unread pipe must never deadlock, must count drops, and never tear JSONL.
    {
        ScopedStderrPipe pipe_guard;
        baas::BAASLogConfig cfg;
        cfg.mode = baas::BAASLogMode::STDERR_ONLY;
        cfg.stderr_format = baas::BAASLogFormat::JSONL;
        cfg.default_level = baas::BAASLogLevel::INFO;
        cfg.role = "ocr_serve";

        std::string captured;
        std::uint64_t drops = 0;
        {
            baas::BAASLogSystemGuard guard(cfg);
            const auto log = baas::baas_get_logger("stderr.stress");
            const std::string payload(180, 'Z');

            const auto start = std::chrono::steady_clock::now();
            for (int i = 0; i < 400; ++i) {
                BAAS_LOG_INFO(log, "flood.line", "seq", i, "pad", payload);
            }
            baas::BAASLogSystem::flush();
            const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - start
            ).count();
            REQUIRE(elapsed_ms < 3000, "Non-blocking stderr sink must never deadlock on a full pipe");

            drops = baas::BAASLogSystem::stderr_dropped_count();
            REQUIRE(drops > 0, "Overflowing full pipe must record dropped lines");

            // Drain pipe to make room, then log + flush so latched tail and drop WARN are emitted cleanly.
            captured += pipe_guard.drain_available_now();
            BAAS_LOG_INFO(log, "after.drain", "ok", true);
            baas::BAASLogSystem::flush();
            captured += pipe_guard.drain_available_now();
        }
        captured += pipe_guard.read_all_after_close_write();

        REQUIRE(!captured.empty(), "Expected non-empty JSONL output from stderr pipe");
        std::istringstream iss(captured);
        std::string line;
        std::size_t parsed_count = 0;
        bool saw_drop_warn = false;
        while (std::getline(iss, line)) {
            if (!line.empty() && line.back() == '\r') {
                line.pop_back();
            }
            if (line.empty()) {
                continue;
            }
            const auto row = nlohmann::json::parse(line);
            REQUIRE(row.at("source") == "baas_cpp", "Every stderr JSONL row must carry source=baas_cpp");
            if (row.at("event") == "log.stderr_dropped") {
                saw_drop_warn = true;
                REQUIRE(row.at("level") == "warn", "Drop notice must be WARN");
                REQUIRE(row.at("fields").at("dropped").get<std::uint64_t>() > 0,
                        "Drop notice must report dropped > 0");
            }
            ++parsed_count;
        }
        REQUIRE(parsed_count > 0, "Expected parsed JSONL rows from stderr pipe");
        REQUIRE(saw_drop_warn, "Expected periodic WARN log.stderr_dropped after pipe drained");
    }
}

void test_redaction_and_ringbuffer_emergency_flush()
{
    ScopedTempDir tmp("baas_log_redact_ring");
    const std::string env_secret = "baas_env_token_secret_9f8e7d6c";
    const std::string cfg_secret = "baas_cfg_secret_1a2b3c4d";
    ScopedEnvVar env_guard("BAAS_IPC_TOKEN", env_secret.c_str());

    baas::BAASLogConfig cfg;
    cfg.mode = baas::BAASLogMode::FILE_ONLY;
    cfg.log_dir = tmp.path();
    cfg.default_level = baas::BAASLogLevel::DEBUG;
    cfg.ringbuffer_capacity = 512;
    cfg.redact_env_ipc_token = true;
    cfg.redact_secrets = {cfg_secret};

    std::filesystem::path active_file;
    const std::filesystem::path crash_tail = tmp.path() / "crash.tail.jsonl";
    {
        baas::BAASLogSystemGuard guard(cfg);
        active_file = baas::BAASLogSystem::current_log_file();
        const auto log = baas::baas_get_logger("security.test");

        BAAS_LOG_INFO(
                log,
                "auth.header_" + env_secret,
                "bearer", "Bearer " + env_secret,
                "extra", "key=" + cfg_secret
        );
        for (int i = 0; i < 600; ++i) {
            BAAS_LOG_DEBUG(log, "ring.seq", "seq", i);
        }
        baas::BAASLogSystem::flush();
        REQUIRE(baas::BAASLogSystem::emergency_flush_to(crash_tail),
                "emergency_flush_to must succeed");
    }

    const auto file_lines = read_lines(active_file);
    REQUIRE(file_lines.size() == 601, "Expected 601 lines in file");
    REQUIRE(file_lines[0].find(env_secret) == std::string::npos,
            "BAAS_IPC_TOKEN env secret must never leak to disk");
    REQUIRE(file_lines[0].find(cfg_secret) == std::string::npos,
            "Configured secret must never leak to disk");
    const auto first_row = nlohmann::json::parse(file_lines[0]);
    REQUIRE(first_row.at("event") == "auth.header_[REDACTED]", "Event secret must be redacted");
    REQUIRE(first_row.at("fields").at("bearer") == "Bearer [REDACTED]",
            "Field env secret must be redacted");
    REQUIRE(first_row.at("fields").at("extra") == "key=[REDACTED]",
            "Field config secret must be redacted");

    const auto ring_lines = read_lines(crash_tail);
    REQUIRE(ring_lines.size() == 512, "Ringbuffer emergency flush must contain exact last 512 entries");
    const auto ring_first = nlohmann::json::parse(ring_lines.front());
    const auto ring_last = nlohmann::json::parse(ring_lines.back());
    REQUIRE(ring_first.at("source") == "baas_cpp" && ring_last.at("source") == "baas_cpp",
            "Ringbuffer JSONL entries must contain source=baas_cpp");
    REQUIRE(ring_first.at("fields").at("seq").get<int>() == 88 &&
                    ring_last.at("fields").at("seq").get<int>() == 599,
            "Ringbuffer must retain exact sliding window 88..599");
}

void test_concurrent_log_flush_shutdown_init_stress()
{
    ScopedTempDir tmp("baas_log_lifecycle_stress");
    std::atomic<bool> stop_workers{false};
    std::atomic<int> worker_errors{0};

    const auto log_a = baas::baas_get_logger("stress.alpha");
    const auto log_b = baas::baas_get_logger("stress.beta");

    std::vector<std::thread> workers;
    for (int t = 0; t < 4; ++t) {
        workers.emplace_back([&, t]() {
            try {
                int i = 0;
                while (!stop_workers.load(std::memory_order_relaxed)) {
                    BAAS_LOG_INFO(log_a, "stress.msg", "t", t, "i", i++);
                    BAAS_LOG_WARN(log_b, "stress.warn", "t", t, "i", i);
                }
            } catch (...) {
                worker_errors.fetch_add(1);
            }
        });
    }
    for (int f = 0; f < 2; ++f) {
        workers.emplace_back([&]() {
            try {
                while (!stop_workers.load(std::memory_order_relaxed)) {
                    baas::BAASLogSystem::flush();
                }
            } catch (...) {
                worker_errors.fetch_add(1);
            }
        });
    }

    for (int round = 0; round < 12; ++round) {
        baas::BAASLogConfig cfg;
        cfg.mode = (round % 2 == 0) ? baas::BAASLogMode::FILE_ONLY : baas::BAASLogMode::NULL_SINK;
        cfg.log_dir = tmp.path() / ("round_" + std::to_string(round));
        cfg.default_level = baas::BAASLogLevel::INFO;
        cfg.role = (round == 0) ? std::string("bad\xFF" "role") : std::string("stress");
        cfg.config_id = (round == 0) ? std::string("bad\xFE" "cfg") : std::string("c0");
        baas::BAASLogSystem::init(cfg);
        baas::BAASLogSystem::set_level_filter("stress.alpha", baas::BAASLogLevel::DEBUG);
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        baas::BAASLogSystem::flush();
        baas::BAASLogSystem::shutdown();
    }

    stop_workers.store(true, std::memory_order_relaxed);
    for (auto& w : workers) {
        w.join();
    }
    REQUIRE(worker_errors.load() == 0,
            "Concurrent log + flush + init/shutdown stress must have zero errors or crashes");
    baas_test::verify_win32_macro_pollution_immunity();
}

} // namespace

int main()
{
    try {
        test_lazy_init_zero_cwd_and_safe_noop();
        test_disabled_level_short_circuit_and_dynamic_filters();
        test_style_a_all_types_escaping_unicode_paths_and_layout();
        test_bound_context_and_throttling();
        test_high_concurrency_8x5000_zero_loss();
        test_midnight_rollover_and_size_rotation();
        test_retention_skips_locked_files();
        test_nonblocking_stderr_full_pipe_and_file_only_zero_stderr();
        test_redaction_and_ringbuffer_emergency_flush();
        test_concurrent_log_flush_shutdown_init_stress();
        baas::BAASLogSystem::shutdown();
        std::cout << "BAASLoggingTest PASSED all checks.\n";
        return 0;
    } catch (const std::exception& ex) {
        baas::BAASLogSystem::shutdown();
        std::cerr << "BAASLoggingTest FAILED: " << ex.what() << '\n';
        return 1;
    }
}
