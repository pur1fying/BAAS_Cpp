#include "config/BAASOcrRuntimeSettings.h"
#include "host/BAASAppHost.h"
#include "host/BAASBattleControlToken.h"
#include "host/BAASControlChannel.h"
#include "host/BAASCrashReport.h"
#include "host/BAASEventPublisher.h"
#include "host/BAASIFrameCodec.h"
#include "host/BAASProcessControl.h"
#include "host/BAASRuntimeInstanceLock.h"

#if defined(SPDLOG_VERSION) || defined(SPDLOG_H)
#error "BAAS::AppHost public headers must not leak <spdlog/*>!"
#endif
#if defined(SIMDUTF_H)
#error "BAAS::AppHost public headers must not leak <simdutf.h>!"
#endif
#if defined(CPPHTTPLIB_HTTPLIB_H)
#error "BAAS::AppHost public headers must not leak <httplib.h>!"
#endif
#if defined(OPENCV_ALL_HPP) || defined(OPENCV_CORE_HPP) || defined(CV_VERSION)
#error "BAAS::AppHost public headers must not leak OpenCV!"
#endif
#if defined(_WINDOWS_) || defined(WIN32_LEAN_AND_MEAN)
#error "BAAS::AppHost public headers must not leak <windows.h>!"
#endif

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <aclapi.h>
#else
#include <cerrno>
#include <csignal>
#include <fcntl.h>
#include <poll.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <random>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

#include "log/BAASLogSystem.h"
#include "log/BAASModuleLogger.h"
#include "utils/BAASSystemUtil.h"
#include "utils/BAASTextUtil.h"

namespace {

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

std::filesystem::path current_executable_path(const char* argv0)
{
#ifdef _WIN32
    std::vector<wchar_t> buf(32768, L'\0');
    const DWORD len = GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
    REQUIRE(len > 0 && len < buf.size(), "GetModuleFileNameW failed");
    return std::filesystem::path(buf.data(), buf.data() + len);
#else
    std::error_code ec;
    const auto proc_self = std::filesystem::read_symlink("/proc/self/exe", ec);
    if (!ec && !proc_self.empty()) {
        return proc_self;
    }
    return std::filesystem::absolute(std::filesystem::path(argv0));
#endif
}

std::string read_file_bytes(const std::filesystem::path& path)
{
    std::ifstream in(path, std::ios::in | std::ios::binary);
    REQUIRE(in.is_open(), "Failed to open file: " + baas::BAASTextUtil::path_to_utf8(path));
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

void write_file_bytes(
        const std::filesystem::path& path,
        const std::string& data
)
{
    if (path.has_parent_path()) {
        std::filesystem::create_directories(path.parent_path());
    }
    std::ofstream out(path, std::ios::out | std::ios::binary | std::ios::trunc);
    REQUIRE(out.is_open(), "Failed to write file: " + baas::BAASTextUtil::path_to_utf8(path));
    out.write(data.data(), static_cast<std::streamsize>(data.size()));
    out.flush();
}

#ifdef _WIN32
struct WinPipe {
    HANDLE read_end = INVALID_HANDLE_VALUE;
    HANDLE write_end = INVALID_HANDLE_VALUE;

    WinPipe(
            bool inherit_read,
            bool inherit_write,
            DWORD buffer_size = 0
    )
    {
        SECURITY_ATTRIBUTES sa{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
        REQUIRE(CreatePipe(&read_end, &write_end, &sa, buffer_size) != 0, "CreatePipe failed");
        if (!inherit_read) {
            REQUIRE(SetHandleInformation(read_end, HANDLE_FLAG_INHERIT, 0) != 0,
                    "SetHandleInformation(read) failed");
        }
        if (!inherit_write) {
            REQUIRE(SetHandleInformation(write_end, HANDLE_FLAG_INHERIT, 0) != 0,
                    "SetHandleInformation(write) failed");
        }
    }

    ~WinPipe()
    {
        close_read();
        close_write();
    }

    void close_read() noexcept
    {
        if (read_end != INVALID_HANDLE_VALUE) {
            CloseHandle(read_end);
            read_end = INVALID_HANDLE_VALUE;
        }
    }

    void close_write() noexcept
    {
        if (write_end != INVALID_HANDLE_VALUE) {
            CloseHandle(write_end);
            write_end = INVALID_HANDLE_VALUE;
        }
    }
};

struct SpawnedProcess {
    HANDLE process = nullptr;
    DWORD pid = 0;

    ~SpawnedProcess()
    {
        if (process != nullptr) {
            CloseHandle(process);
        }
    }
};

SpawnedProcess spawn_win_process(
        const std::filesystem::path& exe,
        const std::vector<std::string>& args,
        const std::vector<HANDLE>& inherited_handles,
        bool inherit_all_if_empty = false
)
{
    std::wstring cmdline = baas::BAASSystemUtil::quote_windows_arg(exe.wstring());
    for (const std::string& arg : args) {
        std::u16string u16;
        REQUIRE(baas::BAASTextUtil::utf8_to_utf16le(arg, u16).ok, "UTF-8 arg conversion failed");
        std::wstring warg(u16.begin(), u16.end());
        cmdline.push_back(L' ');
        cmdline.append(baas::BAASSystemUtil::quote_windows_arg(warg));
    }
    std::vector<wchar_t> mutable_cmd(cmdline.begin(), cmdline.end());
    mutable_cmd.push_back(L'\0');

    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof(STARTUPINFOW);
    DWORD flags = CREATE_NO_WINDOW;
    BOOL inherit = inherit_all_if_empty ? TRUE : FALSE;

    std::vector<std::uint8_t> attr_buf;
    std::vector<HANDLE> handles_copy = inherited_handles;
    bool attr_init = false;
    if (!handles_copy.empty()) {
        SIZE_T req = 0;
        InitializeProcThreadAttributeList(nullptr, 1, 0, &req);
        attr_buf.resize(req);
        auto* list = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attr_buf.data());
        REQUIRE(InitializeProcThreadAttributeList(list, 1, 0, &req) != 0,
                "InitializeProcThreadAttributeList failed");
        attr_init = true;
        REQUIRE(UpdateProcThreadAttribute(
                        list,
                        0,
                        PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                        handles_copy.data(),
                        handles_copy.size() * sizeof(HANDLE),
                        nullptr,
                        nullptr
                ) != 0,
                "UpdateProcThreadAttribute failed");
        si.StartupInfo.cb = sizeof(STARTUPINFOEXW);
        si.lpAttributeList = list;
        flags |= EXTENDED_STARTUPINFO_PRESENT;
        inherit = TRUE;
    }

    PROCESS_INFORMATION pi{};
    const BOOL ok = CreateProcessW(
            exe.c_str(),
            mutable_cmd.data(),
            nullptr,
            nullptr,
            inherit,
            flags,
            nullptr,
            nullptr,
            &si.StartupInfo,
            &pi
    );
    if (attr_init) {
        DeleteProcThreadAttributeList(si.lpAttributeList);
    }
    REQUIRE(ok != 0, "CreateProcessW failed with code " + std::to_string(GetLastError()));
    CloseHandle(pi.hThread);
    return SpawnedProcess{pi.hProcess, pi.dwProcessId};
}

void write_pipe_line(
        HANDLE h,
        const std::string& line
)
{
    const std::string wire = line + "\n";
    DWORD written = 0;
    REQUIRE(WriteFile(h, wire.data(), static_cast<DWORD>(wire.size()), &written, nullptr) != 0 &&
                    written == wire.size(),
            "WriteFile to child control pipe failed");
}

bool read_pipe_line(
        HANDLE h,
        std::string& buffer,
        std::string& line_out
)
{
    for (;;) {
        const std::size_t nl = buffer.find('\n');
        if (nl != std::string::npos) {
            line_out = buffer.substr(0, nl);
            if (!line_out.empty() && line_out.back() == '\r') {
                line_out.pop_back();
            }
            buffer.erase(0, nl + 1U);
            return true;
        }
        char chunk[4096];
        DWORD got = 0;
        if (!ReadFile(h, chunk, sizeof(chunk), &got, nullptr) || got == 0) {
            return false;
        }
        buffer.append(chunk, got);
    }
}
#else
struct PosixPipe {
    int read_fd = -1;
    int write_fd = -1;

    PosixPipe(
            bool inherit_read,
            bool inherit_write
    )
    {
        int fds[2] = {-1, -1};
        REQUIRE(::pipe(fds) == 0, "pipe() failed");
        read_fd = fds[0];
        write_fd = fds[1];
        if (!inherit_read) {
            (void)::fcntl(read_fd, F_SETFD, FD_CLOEXEC);
        }
        if (!inherit_write) {
            (void)::fcntl(write_fd, F_SETFD, FD_CLOEXEC);
        }
    }

    ~PosixPipe()
    {
        close_read();
        close_write();
    }

    void close_read() noexcept
    {
        if (read_fd >= 0) {
            ::close(read_fd);
            read_fd = -1;
        }
    }

    void close_write() noexcept
    {
        if (write_fd >= 0) {
            ::close(write_fd);
            write_fd = -1;
        }
    }
};

pid_t spawn_posix_process(
        const std::filesystem::path& exe,
        const std::vector<std::string>& args
)
{
    std::vector<std::string> argv_storage;
    argv_storage.push_back(baas::BAASTextUtil::path_to_utf8(exe));
    for (const auto& a : args) {
        argv_storage.push_back(a);
    }
    std::vector<char*> argv_ptrs;
    argv_ptrs.reserve(argv_storage.size() + 1U);
    for (auto& s : argv_storage) {
        argv_ptrs.push_back(s.data());
    }
    argv_ptrs.push_back(nullptr);

    const pid_t pid = ::fork();
    REQUIRE(pid >= 0, "fork() failed");
    if (pid == 0) {
        ::execv(argv_ptrs[0], argv_ptrs.data());
        ::_exit(127);
    }
    return pid;
}

void write_fd_line(
        int fd,
        const std::string& line
)
{
    const std::string wire = line + "\n";
    const ssize_t n = ::write(fd, wire.data(), wire.size());
    REQUIRE(n == static_cast<ssize_t>(wire.size()), "write() to child control pipe failed");
}

bool read_fd_line(
        int fd,
        std::string& buffer,
        std::string& line_out
)
{
    for (;;) {
        const std::size_t nl = buffer.find('\n');
        if (nl != std::string::npos) {
            line_out = buffer.substr(0, nl);
            if (!line_out.empty() && line_out.back() == '\r') {
                line_out.pop_back();
            }
            buffer.erase(0, nl + 1U);
            return true;
        }
        char chunk[4096];
        const ssize_t got = ::read(fd, chunk, sizeof(chunk));
        if (got <= 0) {
            return false;
        }
        buffer.append(chunk, static_cast<std::size_t>(got));
    }
}
#endif

// ---------------------------------------------------------------------------
// Child Probe Modes
// ---------------------------------------------------------------------------

int run_child_sleep(int argc, char** argv)
{
    const int ms = argc >= 3 ? std::atoi(argv[2]) : 3000;
    std::this_thread::sleep_for(std::chrono::milliseconds(ms));
    return 0;
}

int run_child_control_echo(
        int argc,
        char** argv,
        const std::filesystem::path& exe_path
)
{
    std::intptr_t in_h = -1;
    std::intptr_t out_h = -1;
    std::filesystem::path log_dir;
    for (int i = 2; i + 1 < argc; i += 2) {
        const std::string key = argv[i];
        const std::string val = argv[i + 1];
        if (key == "--in") {
            in_h = static_cast<std::intptr_t>(std::stoll(val));
        } else if (key == "--out") {
            out_h = static_cast<std::intptr_t>(std::stoll(val));
        } else if (key == "--log-dir") {
            log_dir = baas::BAASTextUtil::utf8_to_path(val);
        }
    }

    baas::BAASAppHostConfig cfg;
    cfg.role = "control_echo";
    cfg.enable_logging = true;
    cfg.log_config.mode = baas::BAASLogMode::FILE_ONLY;
    cfg.log_config.log_dir = log_dir;
    cfg.log_config.default_level = baas::BAASLogLevel::WARN;
    cfg.log_config.role = "control_echo";

    cfg.enable_control_channel = true;
    cfg.control_channel_config.mode = baas::BAASControlTransportMode::INHERITED_HANDLES;
    cfg.control_channel_config.in_handle = in_h;
    cfg.control_channel_config.out_handle = out_h;
    cfg.control_channel_config.role = "control_echo";

    std::shared_ptr<baas::BAASEventPublisher> publisher;
    std::atomic<bool> shutdown_seen{false};
    std::mutex done_mutex;
    std::condition_variable done_cv;

    cfg.control_channel_config.on_shutdown_requested = [&](const std::string& reason) {
        if (publisher) {
            publisher->emit_run_cancelled("idle", reason);
        }
        {
            std::lock_guard<std::mutex> lock(done_mutex);
            shutdown_seen.store(true, std::memory_order_release);
        }
        done_cv.notify_all();
    };

    baas::BAASAppHost host(std::move(cfg));
    auto channel = host.control_channel();
    publisher = baas::BAASEventPublisher::to_control_channel(
            channel,
            baas::BAASEventIdentity{"wf_test", "res_v1", "run_1", 1}
    );

    const auto probe_log = baas::baas_get_logger("autofight.test.probe");

    channel->register_method("test.check_inherit", [channel](const nlohmann::json&) {
        bool in_inh = true;
        bool out_inh = true;
#ifdef _WIN32
        DWORD in_flags = 0;
        DWORD out_flags = 0;
        const HANDLE ih = reinterpret_cast<HANDLE>(channel->native_in_handle());
        const HANDLE oh = reinterpret_cast<HANDLE>(channel->native_out_handle());
        if (GetHandleInformation(ih, &in_flags)) {
            in_inh = (in_flags & HANDLE_FLAG_INHERIT) != 0;
        }
        if (GetHandleInformation(oh, &out_flags)) {
            out_inh = (out_flags & HANDLE_FLAG_INHERIT) != 0;
        }
#else
        const int ifd = static_cast<int>(channel->native_in_handle());
        const int ofd = static_cast<int>(channel->native_out_handle());
        const int iflags = ::fcntl(ifd, F_GETFD);
        const int oflags = ::fcntl(ofd, F_GETFD);
        if (iflags >= 0) {
            in_inh = (iflags & FD_CLOEXEC) == 0;
        }
        if (oflags >= 0) {
            out_inh = (oflags & FD_CLOEXEC) == 0;
        }
#endif
        return baas::BAASControlRpcResult::success({
                {"in_inheritable", in_inh},
                {"out_inheritable", out_inh}
        });
    });

    channel->register_method("test.causal_burst", [publisher](const nlohmann::json&) {
        publisher->emit_state_entered("s_open");
        publisher->emit_action_started("s_open", "act_1");
        publisher->emit_transition_selected("s_open", "s_next", "conditional", 0U);
        return baas::BAASControlRpcResult::success({
                {"ok", true},
                {"last_seq", publisher->last_seq()}
        });
    });

    channel->register_method("test.emit_log", [probe_log](const nlohmann::json& params) {
        const std::string tag = params.value("tag", "probe");
        const bool dbg = probe_log.should_log(baas::BAASLogLevel::DEBUG);
        const bool inf = probe_log.should_log(baas::BAASLogLevel::INFO);
        BAAS_LOG_DEBUG(probe_log, "probe.debug_event", "tag", tag);
        BAAS_LOG_INFO(probe_log, "probe.info_event", "tag", tag);
        return baas::BAASControlRpcResult::success({
                {"should_log_debug", dbg},
                {"should_log_info", inf}
        });
    });

    channel->register_method("test.spawn_grandchild", [exe_path](const nlohmann::json&) {
        std::int64_t gc_pid = 0;
#ifdef _WIN32
        // Deliberately pass bInheritHandles=TRUE so any leaked inheritable handle would be inherited!
        SpawnedProcess gc = spawn_win_process(exe_path, {"--child-sleep", "5000"}, {}, true);
        gc_pid = static_cast<std::int64_t>(gc.pid);
#else
        const pid_t gc = spawn_posix_process(exe_path, {"--child-sleep", "5000"});
        gc_pid = static_cast<std::int64_t>(gc);
#endif
        return baas::BAASControlRpcResult::success({{"grandchild_pid", gc_pid}});
    });

    {
        std::unique_lock<std::mutex> lock(done_mutex);
        done_cv.wait_for(lock, std::chrono::seconds(15), [&]() {
            return shutdown_seen.load(std::memory_order_acquire);
        });
    }

    host.shutdown();
    return shutdown_seen.load(std::memory_order_acquire) ? 0 : 1;
}

int run_child_watchdog_child(int argc, char** argv)
{
    if (argc < 4) {
        return 2;
    }
    const std::int64_t parent_pid = std::stoll(argv[2]);
    const std::filesystem::path marker_base = baas::BAASTextUtil::utf8_to_path(argv[3]);

    auto token = std::make_shared<baas::BAASBattleControlToken>();
    baas::BAASProcessControlConfig cfg;
    cfg.parent_pid = parent_pid;
    cfg.handle_os_signals = false;
    cfg.control_token = token;

    baas::BAASProcessControl control(cfg);
    std::filesystem::path ready_path = marker_base;
    ready_path += ".ready";
    write_file_bytes(ready_path, "ready");
    control.wait_until_stopped();

    const std::string status =
            std::string(token->is_cancelled() ? "cancelled:" : "not_cancelled:") +
            control.stop_reason();
    std::filesystem::path done_path = marker_base;
    done_path += ".done";
    write_file_bytes(done_path, status);
    control.stop();
    return token->is_cancelled() ? 0 : 3;
}

int run_child_watchdog_parent(
        int argc,
        char** argv,
        const std::filesystem::path& exe_path
)
{
    if (argc < 3) {
        return 2;
    }
    const std::string marker = argv[2];
    const std::string my_pid = std::to_string(baas::BAASProcessControl::current_pid());
    std::filesystem::path gcpid_path = baas::BAASTextUtil::utf8_to_path(marker);
    gcpid_path += ".gcpid";

#ifdef _WIN32
    SpawnedProcess grandchild =
            spawn_win_process(exe_path, {"--child-watchdog-child", my_pid, marker}, {});
    write_file_bytes(gcpid_path, std::to_string(grandchild.pid));
#else
    const pid_t gc_pid =
            spawn_posix_process(exe_path, {"--child-watchdog-child", my_pid, marker});
    write_file_bytes(gcpid_path, std::to_string(gc_pid));
#endif
    std::this_thread::sleep_for(std::chrono::seconds(30));
    return 0;
}

int run_child_guarded_stdio()
{
    std::atomic<bool> done{false};
    std::mutex mtx;
    std::condition_variable cv;

    baas::BAASControlChannelConfig cfg;
    cfg.mode = baas::BAASControlTransportMode::GUARDED_STDIO;
    cfg.role = "guarded_probe";
    cfg.on_shutdown_requested = [&](const std::string&) {
        {
            std::lock_guard<std::mutex> lock(mtx);
            done.store(true, std::memory_order_release);
        }
        cv.notify_all();
    };

    baas::BAASControlChannel ch;
    ch.start(std::move(cfg));

    // Deliberate stray stdout writes must land on stderr and NEVER corrupt control frames.
    std::printf("STRAY_PRINTF_GARBAGE\n");
    std::fflush(stdout);
    std::cout << "STRAY_COUT_GARBAGE\n" << std::flush;

    {
        std::unique_lock<std::mutex> lock(mtx);
        cv.wait_for(lock, std::chrono::seconds(10), [&]() {
            return done.load(std::memory_order_acquire);
        });
    }
    ch.stop(true);
    return done.load(std::memory_order_acquire) ? 0 : 1;
}

int run_child_crash_probe(int argc, char** argv)
{
    if (argc < 3) {
        return 2;
    }
    const std::filesystem::path dump_dir = baas::BAASTextUtil::utf8_to_path(argv[2]);

    baas::BAASLogConfig log_cfg;
    log_cfg.mode = baas::BAASLogMode::NULL_SINK;
    log_cfg.default_level = baas::BAASLogLevel::INFO;
    log_cfg.ringbuffer_capacity = 512;
    log_cfg.role = "crash_probe";
    baas::BAASLogSystem::init(log_cfg);

    baas::BAASCrashReportConfig crash_cfg;
    crash_cfg.dump_dir = dump_dir;
    crash_cfg.max_dump_files = 5;
    crash_cfg.flush_log_tail_after_dump = true;

    baas::BAASCrashReport report;
    if (!report.install(crash_cfg)) {
        return 3;
    }

    const auto probe_log = baas::baas_get_logger("crash.probe");
    BAAS_LOG_INFO(probe_log, "crash.probe.sentinel", "seq", 42, "marker", "before_seh_fault");
    baas::BAASLogSystem::flush();

#ifdef _WIN32
    RaiseException(0xE0424141U, EXCEPTION_NONCONTINUABLE, 0, nullptr);
#else
    std::raise(SIGABRT);
#endif
    return 4;
}

// ---------------------------------------------------------------------------
// Test 1: 2-Process Inherited Pipe + RPC + Causal Order + Inherit Stripping
// ---------------------------------------------------------------------------

void test_two_process_inherited_control_channel(const std::filesystem::path& exe_path)
{
    ScopedTempDir tmp("baas_host_2proc");

#ifdef _WIN32
    WinPipe parent_to_child(true, false);
    WinPipe child_to_parent(false, true);

    const std::string in_arg =
            std::to_string(reinterpret_cast<std::intptr_t>(parent_to_child.read_end));
    const std::string out_arg =
            std::to_string(reinterpret_cast<std::intptr_t>(child_to_parent.write_end));

    SpawnedProcess child = spawn_win_process(
            exe_path,
            {
                    "--child-control-echo",
                    "--in", in_arg,
                    "--out", out_arg,
                    "--log-dir", baas::BAASTextUtil::path_to_utf8(tmp.path())
            },
            {parent_to_child.read_end, child_to_parent.write_end}
    );
    parent_to_child.close_read();
    child_to_parent.close_write();

    auto send_req = [&](const nlohmann::json& req) {
        write_pipe_line(parent_to_child.write_end, req.dump());
    };
    std::string rx_buf;
    auto recv_msg = [&]() -> nlohmann::json {
        std::string line;
        REQUIRE(read_pipe_line(child_to_parent.read_end, rx_buf, line),
                "Unexpected EOF from child control pipe");
        return nlohmann::json::parse(line);
    };
    const std::int64_t expected_pid = static_cast<std::int64_t>(child.pid);
#else
    PosixPipe parent_to_child(true, false);
    PosixPipe child_to_parent(false, true);

    const pid_t child_pid = spawn_posix_process(
            exe_path,
            {
                    "--child-control-echo",
                    "--in", std::to_string(parent_to_child.read_fd),
                    "--out", std::to_string(child_to_parent.write_fd),
                    "--log-dir", baas::BAASTextUtil::path_to_utf8(tmp.path())
            }
    );
    parent_to_child.close_read();
    child_to_parent.close_write();

    auto send_req = [&](const nlohmann::json& req) {
        write_fd_line(parent_to_child.write_fd, req.dump());
    };
    std::string rx_buf;
    auto recv_msg = [&]() -> nlohmann::json {
        std::string line;
        REQUIRE(read_fd_line(child_to_parent.read_fd, rx_buf, line),
                "Unexpected EOF from child control pipe");
        return nlohmann::json::parse(line);
    };
    const std::int64_t expected_pid = static_cast<std::int64_t>(child_pid);
#endif

    // 1. Verify inheritability was stripped immediately on startup.
    send_req({{"jsonrpc", "2.0"}, {"id", 1}, {"method", "test.check_inherit"}, {"params", {}}});
    const auto r1 = recv_msg();
    REQUIRE(r1.at("id") == 1, "RPC id 1 mismatch");
    REQUIRE(r1.at("result").at("in_inheritable").get<bool>() == false,
            "Control in handle must have inheritability stripped immediately");
    REQUIRE(r1.at("result").at("out_inheritable").get<bool>() == false,
            "Control out handle must have inheritability stripped immediately");

    // 2. Verify built-in host.ping and host.info.
    send_req({{"jsonrpc", "2.0"}, {"id", 2}, {"method", "host.ping"}, {"params", {}}});
    const auto r2 = recv_msg();
    REQUIRE(r2.at("id") == 2 && r2.at("result").at("ok").get<bool>(), "host.ping failed");
    REQUIRE(r2.at("result").at("pid").get<std::int64_t>() == expected_pid, "host.ping pid mismatch");
    REQUIRE(r2.at("result").at("role") == "control_echo", "host.ping role mismatch");
    REQUIRE(r2.at("result").at("ts_ms").get<std::int64_t>() > 0, "host.ping ts_ms invalid");

    send_req({{"jsonrpc", "2.0"}, {"id", 3}, {"method", "host.info"}, {"params", {}}});
    const auto r3 = recv_msg();
    REQUIRE(r3.at("result").at("protocol") == "host.control_rpc.v1", "host.info protocol mismatch");
    REQUIRE(r3.at("result").at("transport_mode") == "inherited_handles",
            "host.info transport_mode mismatch");
    REQUIRE(r3.at("result").at("codec") == "ndjson", "host.info codec mismatch");

    // 3. Verify host.set_log_level atomically hot-changes logger level and host.flush_logs flushes it.
    send_req({{"jsonrpc", "2.0"}, {"id", 4}, {"method", "test.emit_log"}, {"params", {{"tag", "before"}}}});
    const auto r4 = recv_msg();
    REQUIRE(r4.at("result").at("should_log_debug").get<bool>() == false,
            "DEBUG must be disabled before host.set_log_level");

    send_req({
            {"jsonrpc", "2.0"},
            {"id", 5},
            {"method", "host.set_log_level"},
            {"params", {{"target", "autofight.test"}, {"level", "debug"}}}
    });
    const auto r5 = recv_msg();
    REQUIRE(r5.at("result").at("ok").get<bool>() && r5.at("result").at("level") == "debug",
            "host.set_log_level failed");

    send_req({
            {"jsonrpc", "2.0"},
            {"id", 6},
            {"method", "test.emit_log"},
            {"params", {{"tag", "hot_level_changed_ok"}}}
    });
    const auto r6 = recv_msg();
    REQUIRE(r6.at("result").at("should_log_debug").get<bool>() == true,
            "DEBUG must take effect immediately after host.set_log_level");

    send_req({{"jsonrpc", "2.0"}, {"id", 7}, {"method", "host.flush_logs"}, {"params", {}}});
    const auto r7 = recv_msg();
    REQUIRE(r7.at("result").at("ok").get<bool>(), "host.flush_logs failed");

    // Verify child log file on disk already has non-zero flushed bytes while child is still alive.
    std::filesystem::path child_log_file;
    for (const auto& entry : std::filesystem::recursive_directory_iterator(tmp.path())) {
        if (entry.is_regular_file() && entry.path().extension() == ".jsonl") {
            child_log_file = entry.path();
            break;
        }
    }
    REQUIRE(!child_log_file.empty() && std::filesystem::file_size(child_log_file) > 0,
            "Child log file must have flushed bytes immediately after host.flush_logs");

    // 4. Verify strict causal Req -> Event(1..3) -> ACK order.
    send_req({{"jsonrpc", "2.0"}, {"id", 8}, {"method", "test.causal_burst"}, {"params", {}}});
    const auto ev1 = recv_msg();
    const auto ev2 = recv_msg();
    const auto ev3 = recv_msg();
    const auto r8 = recv_msg();
    REQUIRE(ev1.at("method") == "event" && ev1.at("params").at("kind") == "state-entered" &&
                    ev1.at("params").at("seq") == 1,
            "Causal event #1 must arrive before RPC ACK");
    REQUIRE(ev2.at("method") == "event" && ev2.at("params").at("kind") == "action-started" &&
                    ev2.at("params").at("seq") == 2,
            "Causal event #2 must arrive before RPC ACK");
    REQUIRE(ev3.at("method") == "event" && ev3.at("params").at("kind") == "transition-selected" &&
                    ev3.at("params").at("seq") == 3,
            "Causal event #3 must arrive before RPC ACK");
    REQUIRE(r8.at("id") == 8 && r8.at("result").at("last_seq") == 3,
            "RPC ACK must arrive strictly AFTER its causal P1 events");

    // 5. Spawn grandchild sleeper, then host.shutdown -> verify immediate EOF (grandchild does NOT hold pipe!).
    send_req({{"jsonrpc", "2.0"}, {"id", 9}, {"method", "test.spawn_grandchild"}, {"params", {}}});
    const auto r9 = recv_msg();
    const std::int64_t grandchild_pid = r9.at("result").at("grandchild_pid").get<std::int64_t>();
    REQUIRE(grandchild_pid > 0, "Grandchild PID must be positive");

    const auto shutdown_start = std::chrono::steady_clock::now();
    send_req({
            {"jsonrpc", "2.0"},
            {"id", 10},
            {"method", "host.shutdown"},
            {"params", {{"reason", "test_done"}}}
    });
    const auto ev_cancel = recv_msg();
    const auto r10 = recv_msg();
    REQUIRE(ev_cancel.at("method") == "event" &&
                    ev_cancel.at("params").at("kind") == "run-cancelled",
            "run-cancelled event must arrive before host.shutdown ACK");
    REQUIRE(r10.at("id") == 10 && r10.at("result").at("stopping").get<bool>(),
            "host.shutdown ACK mismatch");

    // Expect immediate EOF on child_to_parent while grandchild is still sleeping for 5 seconds.
    std::string eof_line;
#ifdef _WIN32
    const bool got_more = read_pipe_line(child_to_parent.read_end, rx_buf, eof_line);
#else
    const bool got_more = read_fd_line(child_to_parent.read_fd, rx_buf, eof_line);
#endif
    const auto eof_elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - shutdown_start
    ).count();
    REQUIRE(!got_more, "Expected EOF after child shutdown");
    REQUIRE(eof_elapsed_ms < 2000,
            "EOF took too long (" + std::to_string(eof_elapsed_ms) +
                    " ms) -- grandchild may have leaked control pipe handle");

#ifdef _WIN32
    REQUIRE(WaitForSingleObject(child.process, 3000) == WAIT_OBJECT_0, "Child did not exit cleanly");
    DWORD child_exit = 99;
    GetExitCodeProcess(child.process, &child_exit);
    REQUIRE(child_exit == 0, "Child exit code must be 0");

    HANDLE gc_h = OpenProcess(
            PROCESS_TERMINATE | SYNCHRONIZE,
            FALSE,
            static_cast<DWORD>(grandchild_pid)
    );
    if (gc_h != nullptr) {
        TerminateProcess(gc_h, 0);
        WaitForSingleObject(gc_h, 3000);
        CloseHandle(gc_h);
    }
#else
    int status = 0;
    REQUIRE(::waitpid(child_pid, &status, 0) == child_pid && WIFEXITED(status) &&
                    WEXITSTATUS(status) == 0,
            "Child did not exit with code 0");
    (void)::kill(static_cast<pid_t>(grandchild_pid), SIGKILL);
#endif

    // Now that the child has exited and closed its exclusive log file, verify exact log contents.
    const std::string child_log_content = read_file_bytes(child_log_file);
    REQUIRE(child_log_content.find("hot_level_changed_ok") != std::string::npos &&
                    child_log_content.find("probe.debug_event") != std::string::npos &&
                    child_log_content.find("\"level\":\"debug\"") != std::string::npos,
            "Child log file must contain hot-enabled DEBUG record");
    REQUIRE(child_log_content.find("\"tag\":\"before\"") == std::string::npos,
            "DEBUG record before host.set_log_level must have been filtered out");
}

// ---------------------------------------------------------------------------
// Test 2: Codec, <5ms Blocking-Read Cancel Latency, P2 Coalescing & UTF-8
// ---------------------------------------------------------------------------

void test_codec_cancel_latency_p2_coalescing_and_legacy()
{
    // 1. BAASNdjsonFrameCodec UTF-8 & max frame length guard.
    baas::BAASNdjsonFrameCodec codec(64U, true);
    std::string wire;
    REQUIRE(codec.encode("{\"ok\":true}", wire) && wire == "{\"ok\":true}\n", "NDJSON encode failed");
    REQUIRE(!codec.encode(std::string(65U, 'a'), wire), "Encode must reject oversized payload");
    REQUIRE(codec.encode(std::string("bad_\xFF\xFE"), wire) &&
                    wire == "bad_\xEF\xBF\xBD\xEF\xBF\xBD\n",
            "Encode must sanitize ill-formed UTF-8");

    std::string rx = "{\"a\":1}\r\n";
    auto dec = codec.try_decode(rx);
    REQUIRE(dec.status == baas::BAASFrameDecodeStatus::FRAME_READY && dec.payload == "{\"a\":1}",
            "NDJSON decode valid frame failed");

    rx = std::string("bad_\xFF\n");
    dec = codec.try_decode(rx);
    REQUIRE(dec.status == baas::BAASFrameDecodeStatus::INVALID_UTF8,
            "Decode must reject invalid UTF-8");

    rx = std::string(100U, 'x'); // No newline, exceeds 64B cap -> must reject without OOM!
    dec = codec.try_decode(rx);
    REQUIRE(dec.status == baas::BAASFrameDecodeStatus::FRAME_TOO_LARGE && rx.empty(),
            "Decode must guard unbounded frames without newline");

    // 2. Blocking-read cancellation latency MUST be < 5 ms (no 25 ms PeekNamedPipe polling!).
    for (int iter = 0; iter < 5; ++iter) {
#ifdef _WIN32
        WinPipe in_pipe(false, false);
        WinPipe out_pipe(false, false);
        baas::BAASControlChannelConfig cfg;
        cfg.mode = baas::BAASControlTransportMode::INHERITED_HANDLES;
        cfg.in_handle = reinterpret_cast<std::intptr_t>(in_pipe.read_end);
        cfg.out_handle = reinterpret_cast<std::intptr_t>(out_pipe.write_end);
        cfg.take_handle_ownership = false;
#else
        PosixPipe in_pipe(false, false);
        PosixPipe out_pipe(false, false);
        baas::BAASControlChannelConfig cfg;
        cfg.mode = baas::BAASControlTransportMode::INHERITED_HANDLES;
        cfg.in_handle = static_cast<std::intptr_t>(in_pipe.read_fd);
        cfg.out_handle = static_cast<std::intptr_t>(out_pipe.write_fd);
        cfg.take_handle_ownership = false;
#endif
        baas::BAASControlChannel channel;
        channel.start(std::move(cfg));
        // Let reader thread settle into blocking ReadFile/poll with write end still open.
        std::this_thread::sleep_for(std::chrono::milliseconds(10));

        const auto t0 = std::chrono::steady_clock::now();
        channel.stop(false);
        const auto elapsed_us = std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now() - t0
        ).count();
        REQUIRE(elapsed_us < 5000,
                "Blocking-read cancel latency must be < 5 ms, got " +
                        std::to_string(elapsed_us) + " us");
    }

    // 3. P2 battle_snapshot coalescing: flood 1,000 snapshots without blocking or OOM.
    {
#ifdef _WIN32
        WinPipe in_pipe(false, false);
        WinPipe out_pipe(false, false, 4096);
        baas::BAASControlChannelConfig cfg;
        cfg.mode = baas::BAASControlTransportMode::INHERITED_HANDLES;
        cfg.in_handle = reinterpret_cast<std::intptr_t>(in_pipe.read_end);
        cfg.out_handle = reinterpret_cast<std::intptr_t>(out_pipe.write_end);
        cfg.take_handle_ownership = false;
#else
        PosixPipe in_pipe(false, false);
        PosixPipe out_pipe(false, false);
        baas::BAASControlChannelConfig cfg;
        cfg.mode = baas::BAASControlTransportMode::INHERITED_HANDLES;
        cfg.in_handle = static_cast<std::intptr_t>(in_pipe.read_fd);
        cfg.out_handle = static_cast<std::intptr_t>(out_pipe.write_fd);
        cfg.take_handle_ownership = false;
#endif
        auto channel = std::make_shared<baas::BAASControlChannel>();
        channel->start(std::move(cfg));
        auto pub = baas::BAASEventPublisher::to_control_channel(
                channel,
                baas::BAASEventIdentity{"wf_p2", "res_p2", "run_p2", 1}
        );

        const std::string pad(256U, 'P');
        const auto flood_t0 = std::chrono::steady_clock::now();
        for (int i = 0; i < 1000; ++i) {
            pub->publish_battle_snapshot({{"frame_idx", i}, {"pad", pad}});
        }
        pub->emit_run_completed("terminal_ok");
        const auto flood_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - flood_t0
        ).count();
        REQUIRE(flood_ms < 250, "1,000 P2 snapshot enqueues must remain non-blocking");

        std::vector<nlohmann::json> received;
        std::thread reader([&]() {
            std::string buf;
            std::string line;
#ifdef _WIN32
            while (read_pipe_line(out_pipe.read_end, buf, line)) {
                received.push_back(nlohmann::json::parse(line));
            }
#else
            while (read_fd_line(out_pipe.read_fd, buf, line)) {
                received.push_back(nlohmann::json::parse(line));
            }
#endif
        });

        channel->stop(true);
        out_pipe.close_write();
        reader.join();

        const auto st = channel->stats();
        REQUIRE(st.p2_coalesced > 0, "Flooding 1,000 P2 snapshots must trigger coalescing");
        REQUIRE(st.p1_sent == 1 && st.p1_dropped == 0, "P1 terminal event must never drop");
        bool saw_completed = false;
        int last_snapshot_idx = -1;
        for (const auto& msg : received) {
            if (msg.value("method", "") == "event" &&
                msg.at("params").value("kind", "") == "run-completed") {
                saw_completed = true;
            } else if (msg.value("method", "") == "battle.snapshot") {
                last_snapshot_idx = msg.at("params").value("frame_idx", -1);
            }
        }
        REQUIRE(saw_completed, "P1 run-completed event must be received after P2 flood");
        REQUIRE(last_snapshot_idx == 999,
                "Final coalesced P2 snapshot (frame_idx=999) must be delivered");
    }

    // 5. Chunked oversized NDJSON frame tail discard (must not smuggle trailing bytes as a new frame).
    {
#ifdef _WIN32
        WinPipe in_pipe(false, false);
        WinPipe out_pipe(false, false);
        baas::BAASControlChannelConfig cfg;
        cfg.mode = baas::BAASControlTransportMode::INHERITED_HANDLES;
        cfg.in_handle = reinterpret_cast<std::intptr_t>(in_pipe.read_end);
        cfg.out_handle = reinterpret_cast<std::intptr_t>(out_pipe.write_end);
        cfg.take_handle_ownership = false;
        cfg.codec = std::make_unique<baas::BAASNdjsonFrameCodec>(256U, true);
        baas::BAASControlChannel ch;
        ch.start(std::move(cfg));

        // Chunk 1: 300 bytes with NO newline -> exceeds 256B cap and triggers discard_until_newline.
        const std::string chunk1(300U, 'A');
        DWORD w1 = 0;
        REQUIRE(WriteFile(in_pipe.write_end, chunk1.data(), static_cast<DWORD>(chunk1.size()),
                          &w1, nullptr) != 0 && w1 == chunk1.size(),
                "WriteFile chunk1 failed");
        std::this_thread::sleep_for(std::chrono::milliseconds(20));

        // Chunk 2: smuggled JSON-RPC payload as tail of oversized line + real valid line after '\n'.
        const std::string chunk2 =
                "{\"jsonrpc\":\"2.0\",\"id\":99,\"method\":\"host.ping\",\"params\":{}}\n"
                "{\"jsonrpc\":\"2.0\",\"id\":100,\"method\":\"host.ping\",\"params\":{}}\n";
        DWORD w2 = 0;
        REQUIRE(WriteFile(in_pipe.write_end, chunk2.data(), static_cast<DWORD>(chunk2.size()),
                          &w2, nullptr) != 0 && w2 == chunk2.size(),
                "WriteFile chunk2 failed");

        std::string rx_buf;
        std::string line;
        bool saw_error = false;
        bool saw_smuggled_99 = false;
        bool saw_valid_100 = false;
        while (read_pipe_line(out_pipe.read_end, rx_buf, line)) {
            const auto msg = nlohmann::json::parse(line);
            if (msg.contains("error")) {
                saw_error = true;
            } else if (msg.contains("id") && msg.at("id") == 99) {
                saw_smuggled_99 = true;
            } else if (msg.contains("id") && msg.at("id") == 100 &&
                       msg.at("result").at("ok").get<bool>()) {
                saw_valid_100 = true;
                break;
            }
        }
        ch.stop(false);
        REQUIRE(saw_error, "Oversized chunk must emit frame error");
        REQUIRE(!saw_smuggled_99, "Tail of oversized line MUST be discarded (no frame smuggling)");
        REQUIRE(saw_valid_100, "Valid frame immediately following oversized line must decode");
#else
        PosixPipe in_pipe(false, false);
        PosixPipe out_pipe(false, false);
        baas::BAASControlChannelConfig cfg;
        cfg.mode = baas::BAASControlTransportMode::INHERITED_HANDLES;
        cfg.in_handle = static_cast<std::intptr_t>(in_pipe.read_fd);
        cfg.out_handle = static_cast<std::intptr_t>(out_pipe.write_fd);
        cfg.take_handle_ownership = false;
        cfg.codec = std::make_unique<baas::BAASNdjsonFrameCodec>(256U, true);
        baas::BAASControlChannel ch;
        ch.start(std::move(cfg));

        const std::string chunk1(300U, 'A');
        REQUIRE(::write(in_pipe.write_fd, chunk1.data(), chunk1.size()) ==
                        static_cast<ssize_t>(chunk1.size()),
                "write chunk1 failed");
        std::this_thread::sleep_for(std::chrono::milliseconds(20));

        const std::string chunk2 =
                "{\"jsonrpc\":\"2.0\",\"id\":99,\"method\":\"host.ping\",\"params\":{}}\n"
                "{\"jsonrpc\":\"2.0\",\"id\":100,\"method\":\"host.ping\",\"params\":{}}\n";
        REQUIRE(::write(in_pipe.write_fd, chunk2.data(), chunk2.size()) ==
                        static_cast<ssize_t>(chunk2.size()),
                "write chunk2 failed");

        std::string rx_buf;
        std::string line;
        bool saw_error = false;
        bool saw_smuggled_99 = false;
        bool saw_valid_100 = false;
        while (read_fd_line(out_pipe.read_fd, rx_buf, line)) {
            const auto msg = nlohmann::json::parse(line);
            if (msg.contains("error")) {
                saw_error = true;
            } else if (msg.contains("id") && msg.at("id") == 99) {
                saw_smuggled_99 = true;
            } else if (msg.contains("id") && msg.at("id") == 100 &&
                       msg.at("result").at("ok").get<bool>()) {
                saw_valid_100 = true;
                break;
            }
        }
        ch.stop(false);
        REQUIRE(saw_error, "Oversized chunk must emit frame error");
        REQUIRE(!saw_smuggled_99, "Tail of oversized line MUST be discarded (no frame smuggling)");
        REQUIRE(saw_valid_100, "Valid frame immediately following oversized line must decode");
#endif
    }

    // 4. BAASEventPublisher UTF-8 sanitization + LEGACY_V1_STDIO stop command.
    {
        std::vector<nlohmann::json> captured;
        auto pub = baas::BAASEventPublisher::to_callback(
                [&](const nlohmann::json& env, baas::BAASControlPriority) {
                    captured.push_back(env);
                },
                baas::BAASEventIdentity{"wf_utf8", "res", "run", 1}
        );
        pub->emit_run_failed("s_err", std::string("win_acp_\xFF\xFE_msg"));
        REQUIRE(captured.size() == 1, "Terminal failed event must never drop on invalid UTF-8");
        REQUIRE(captured[0].at("message").get<std::string>() ==
                        "win_acp_\xEF\xBF\xBD\xEF\xBF\xBD_msg",
                "Invalid UTF-8 bytes must be replaced with U+FFFD");

        auto token = std::make_shared<baas::BAASBattleControlToken>();
#ifdef _WIN32
        WinPipe in_pipe(false, false);
        WinPipe out_pipe(false, false);
        baas::BAASControlChannelConfig cfg;
        cfg.mode = baas::BAASControlTransportMode::LEGACY_V1_STDIO;
        cfg.in_handle = reinterpret_cast<std::intptr_t>(in_pipe.read_end);
        cfg.out_handle = reinterpret_cast<std::intptr_t>(out_pipe.write_end);
        cfg.control_token = token;
        baas::BAASControlChannel ch;
        ch.start(std::move(cfg));
        write_pipe_line(in_pipe.write_end, "stop");
#else
        PosixPipe in_pipe(false, false);
        PosixPipe out_pipe(false, false);
        baas::BAASControlChannelConfig cfg;
        cfg.mode = baas::BAASControlTransportMode::LEGACY_V1_STDIO;
        cfg.in_handle = static_cast<std::intptr_t>(in_pipe.read_fd);
        cfg.out_handle = static_cast<std::intptr_t>(out_pipe.write_fd);
        cfg.control_token = token;
        baas::BAASControlChannel ch;
        ch.start(std::move(cfg));
        write_fd_line(in_pipe.write_fd, "stop");
#endif
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (!token->is_cancelled() && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        REQUIRE(token->is_cancelled(), "LEGACY_V1_STDIO 'stop' line must cancel control token");
        ch.stop(false);
    }
}

void test_guarded_stdio_isolates_stray_stdout(const std::filesystem::path& exe_path)
{
#ifdef _WIN32
    WinPipe p_in(true, false);
    WinPipe p_out(false, true);
    WinPipe p_err(false, true);

    std::wstring cmd = baas::BAASSystemUtil::quote_windows_arg(exe_path.wstring()) +
                       L" --child-guarded-stdio";
    std::vector<wchar_t> mutable_cmd(cmd.begin(), cmd.end());
    mutable_cmd.push_back(L'\0');

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = p_in.read_end;
    si.hStdOutput = p_out.write_end;
    si.hStdError = p_err.write_end;

    PROCESS_INFORMATION pi{};
    REQUIRE(CreateProcessW(exe_path.c_str(), mutable_cmd.data(), nullptr, nullptr, TRUE,
                           CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi) != 0,
            "CreateProcessW for GUARDED_STDIO child failed");
    CloseHandle(pi.hThread);
    SpawnedProcess child{pi.hProcess, pi.dwProcessId};
    p_in.close_read();
    p_out.close_write();
    p_err.close_write();

    write_pipe_line(p_in.write_end, R"({"jsonrpc":"2.0","id":1,"method":"host.ping","params":{}})");
    std::string out_buf;
    std::string line1;
    REQUIRE(read_pipe_line(p_out.read_end, out_buf, line1), "Missing host.ping reply");
    const auto r1 = nlohmann::json::parse(line1);
    REQUIRE(r1.at("id") == 1 && r1.at("result").at("ok").get<bool>(),
            "GUARDED_STDIO host.ping must not be corrupted by stray printf/cout");

    write_pipe_line(p_in.write_end, R"({"jsonrpc":"2.0","id":2,"method":"host.shutdown","params":{}})");
    std::string line2;
    REQUIRE(read_pipe_line(p_out.read_end, out_buf, line2), "Missing host.shutdown reply");
    const auto r2 = nlohmann::json::parse(line2);
    REQUIRE(r2.at("id") == 2 && r2.at("result").at("stopping").get<bool>(),
            "GUARDED_STDIO host.shutdown reply invalid");

    std::string stderr_text;
    char err_chunk[1024];
    DWORD got = 0;
    while (ReadFile(p_err.read_end, err_chunk, sizeof(err_chunk), &got, nullptr) && got > 0) {
        stderr_text.append(err_chunk, got);
    }
    REQUIRE(WaitForSingleObject(child.process, 3000) == WAIT_OBJECT_0,
            "GUARDED_STDIO child did not exit cleanly");
    REQUIRE(stderr_text.find("STRAY_PRINTF_GARBAGE") != std::string::npos &&
                    stderr_text.find("STRAY_COUT_GARBAGE") != std::string::npos,
            "Stray printf/cout must be redirected to stderr in GUARDED_STDIO mode");
#else
    (void)exe_path;
#endif
}

// ---------------------------------------------------------------------------
// Test 3: Parent-Kill Watchdog Test
// ---------------------------------------------------------------------------

void test_parent_kill_watchdog(const std::filesystem::path& exe_path)
{
    ScopedTempDir tmp("baas_host_watchdog");
    const std::string marker_base = baas::BAASTextUtil::path_to_utf8(tmp.path() / "wd");
    const std::filesystem::path ready_file = tmp.path() / "wd.ready";
    const std::filesystem::path done_file = tmp.path() / "wd.done";
    const std::filesystem::path gcpid_file = tmp.path() / "wd.gcpid";

#ifdef _WIN32
    SpawnedProcess mid = spawn_win_process(
            exe_path,
            {"--child-watchdog-parent", marker_base},
            {}
    );
#else
    const pid_t mid_pid = spawn_posix_process(
            exe_path,
            {"--child-watchdog-parent", marker_base}
    );
#endif

    // Wait for grandchild to arm its BAASProcessControl watchdog.
    const auto ready_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!std::filesystem::exists(ready_file) &&
           std::chrono::steady_clock::now() < ready_deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    REQUIRE(std::filesystem::exists(ready_file), "Grandchild watchdog did not become ready");

    // Kill the intermediate parent forcibly!
    const auto kill_time = std::chrono::steady_clock::now();
#ifdef _WIN32
    REQUIRE(TerminateProcess(mid.process, 9) != 0, "TerminateProcess on intermediate parent failed");
    REQUIRE(WaitForSingleObject(mid.process, 2000) == WAIT_OBJECT_0,
            "Intermediate parent did not terminate");
#else
    REQUIRE(::kill(mid_pid, SIGKILL) == 0, "kill(SIGKILL) on intermediate parent failed");
    int st = 0;
    (void)::waitpid(mid_pid, &st, 0);
#endif

    // Verify grandchild detects parent death cleanly within bounded timeout.
    const auto done_deadline = kill_time + std::chrono::seconds(3);
    while (!std::filesystem::exists(done_file) &&
           std::chrono::steady_clock::now() < done_deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    const auto detect_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - kill_time
    ).count();
    REQUIRE(std::filesystem::exists(done_file),
            "Grandchild did not detect intermediate parent death in time");
    REQUIRE(detect_ms < 2500, "Parent-death detection exceeded bounded timeout");

    const std::string done_text = read_file_bytes(done_file);
    REQUIRE(done_text.find("cancelled:") == 0 &&
                    (done_text.find("parent_exited") != std::string::npos ||
                     done_text.find("signal_sigterm") != std::string::npos),
            "Unexpected watchdog stop marker: " + done_text);

    if (std::filesystem::exists(gcpid_file)) {
        const std::int64_t gc_pid = std::stoll(read_file_bytes(gcpid_file));
#ifdef _WIN32
        HANDLE gc_h = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE,
                                  static_cast<DWORD>(gc_pid));
        if (gc_h != nullptr) {
            REQUIRE(WaitForSingleObject(gc_h, 2000) == WAIT_OBJECT_0,
                    "Grandchild did not exit after parent death");
            DWORD code = 99;
            GetExitCodeProcess(gc_h, &code);
            CloseHandle(gc_h);
            REQUIRE(code == 0, "Grandchild exit code must be 0");
        }
#else
        (void)gc_pid;
#endif
    }
    // Verify moving an active BAASProcessControl has zero UAF when watchdog thread runs.
    {
        auto moved_token = std::make_shared<baas::BAASBattleControlToken>();
        baas::BAASProcessControlConfig mv_cfg;
        mv_cfg.parent_pid = baas::BAASProcessControl::current_pid();
        mv_cfg.handle_os_signals = false;
        mv_cfg.control_token = moved_token;
        baas::BAASProcessControl original(mv_cfg);
        baas::BAASProcessControl moved_to(std::move(original));
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        moved_to.request_stop("moved_stop");
        REQUIRE(moved_to.wait_until_stopped_for(std::chrono::seconds(2)),
                "Moved BAASProcessControl must stop cleanly");
        REQUIRE(moved_token->is_cancelled() && moved_to.stop_reason() == "moved_stop",
                "Moved BAASProcessControl must cancel token and record reason");
        moved_to.stop();
    }
}

// ---------------------------------------------------------------------------
// Test 4: BAASBattleControlToken & BAASRunCancelledError Inheritance
// ---------------------------------------------------------------------------

void test_battle_control_token_and_cancelled_error()
{
    baas::BAASBattleControlToken token;
    REQUIRE(!token.is_cancelled() && !token.is_paused() && !token.telemetry_enabled(),
            "Initial token flags must be false");

    token.set_telemetry_enabled(true);
    REQUIRE(token.telemetry_enabled(), "telemetry_enabled toggle failed");

    // Pause and resume on worker thread (zero busy-wait).
    token.request_pause();
    REQUIRE(token.is_paused(), "Token must be paused");
    std::atomic<bool> worker_resumed{false};
    std::thread waiter([&]() {
        const bool ok = token.wait_while_paused();
        worker_resumed.store(ok, std::memory_order_release);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(15));
    REQUIRE(!worker_resumed.load(std::memory_order_acquire), "Worker must block while paused");
    token.resume();
    waiter.join();
    REQUIRE(worker_resumed.load(std::memory_order_acquire), "Worker must wake with true on resume");

    // Verify BAASRunCancelledError inherits HumanTakeOverError and is NEVER swallowed.
    bool cancel_cb_fired = false;
    token.on_cancel([&]() { cancel_cb_fired = true; });
    token.request_cancel("user_stop");
    REQUIRE(cancel_cb_fired && token.is_cancelled() && token.cancel_reason() == "user_stop",
            "Cancel state / callback mismatch");

    bool caught_as_human_takeover = false;
    bool swallowed_as_generic = false;
    try {
        // Mirror auto_handler.cpp:58 / skip_ani_handler.cpp:27 catch structure.
        try {
            token.throw_if_cancelled();
        } catch (const baas::HumanTakeOverError& err) {
            REQUIRE(dynamic_cast<const baas::BAASRunCancelledError*>(&err) != nullptr,
                    "dynamic_cast to BAASRunCancelledError must succeed");
            throw;
        } catch (const std::exception&) {
            swallowed_as_generic = true;
        }
    } catch (const baas::HumanTakeOverError& outer) {
        caught_as_human_takeover = true;
        const std::exception& base_ref = outer;
        REQUIRE(dynamic_cast<const baas::HumanTakeOverError*>(&base_ref) != nullptr,
                "dynamic_cast<const HumanTakeOverError*> must succeed");
    }
    REQUIRE(caught_as_human_takeover && !swallowed_as_generic,
            "BAASRunCancelledError MUST propagate through HumanTakeOverError handlers");
}

// ---------------------------------------------------------------------------
// Test 5: BAASRuntimeInstanceLock Multi-Role, Recovery & SHA-256 Lock Key
// ---------------------------------------------------------------------------

void test_runtime_instance_lock()
{
    ScopedTempDir tmp("baas_host_lock");
    const std::filesystem::path lock_target = tmp.path() / "ocr_serve.runtime.json";

    // 1. Concurrent exclusivity + clean cleanup on destruction.
    {
        baas::BAASRuntimeLockOptions opts;
        opts.expected_role = "ocr_serve";
        baas::BAASRuntimeInstanceLock lock1(lock_target, opts);
        lock1.publish_json({{"role", "ocr_serve"}, {"event", "ready"}, {"pid", 1234}});
        REQUIRE(std::filesystem::exists(lock_target), "Published runtime file must exist");

        bool second_failed = false;
        try {
            baas::BAASRuntimeInstanceLock lock2(lock_target, opts);
        } catch (const baas::RuntimeError&) {
            second_failed = true;
        }
        REQUIRE(second_failed, "Second concurrent lock on same path must fail");
    }
    REQUIRE(!std::filesystem::exists(lock_target),
            "Published runtime file must be removed automatically on lock release");

    // 2. Rejection of mismatched expected_role (no hardcoded 'ocr_serve'!).
    write_file_bytes(lock_target, R"({"role":"ocr_serve","event":"ready"})");
    {
        bool role_rejected = false;
        try {
            baas::BAASRuntimeLockOptions wrong_opts;
            wrong_opts.expected_role = "mcp";
            baas::BAASRuntimeInstanceLock bad_lock(lock_target, wrong_opts);
        } catch (const baas::RuntimeError&) {
            role_rejected = true;
        }
        REQUIRE(role_rejected, "Mismatched expected_role must be rejected");
        REQUIRE(std::filesystem::exists(lock_target), "Rejected file must remain untouched");
    }

    // Matching role succeeds and replaces leftover unlocked file.
    {
        baas::BAASRuntimeLockOptions match_opts;
        match_opts.expected_role = "ocr_serve";
        baas::BAASRuntimeInstanceLock ok_lock(lock_target, match_opts);
        ok_lock.publish_json({{"role", "ocr_serve"}, {"event", "ready"}, {"pid", 5678}});
    }

    // 3. Recovery from empty 0-byte leftover file from a previous mid-write crash.
    const std::filesystem::path empty_leftover = tmp.path() / "mcp.runtime.json";
    write_file_bytes(empty_leftover, "");
    REQUIRE(std::filesystem::file_size(empty_leftover) == 0, "Expected 0-byte leftover file");
    {
        baas::BAASRuntimeLockOptions mcp_opts;
        mcp_opts.expected_role = "mcp";
        baas::BAASRuntimeInstanceLock recovered(empty_leftover, mcp_opts);
        recovered.publish_json({{"role", "mcp"}, {"event", "ready"}});
    }

    // 4. Private runtime dir SHA-256 lock key for mcp workspace isolation.
    const std::filesystem::path workspace = tmp.path() / "user_workspace";
    const std::filesystem::path private_root = tmp.path() / "private_runtime";
    std::filesystem::create_directories(workspace);
    const std::filesystem::path computed =
            baas::baas_runtime_lock_path(workspace, "mcp", private_root);
    const std::string expected_key = baas::BAASTextUtil::sha256_hex(
            baas::BAASTextUtil::path_to_utf8(std::filesystem::weakly_canonical(workspace))
    );
    REQUIRE(computed == private_root / expected_key / "mcp.runtime.json",
            "baas_runtime_lock_path must key by SHA-256 of canonical scope path");
}

// ---------------------------------------------------------------------------
// Test 6: BAASCrashReport (.dmp FIRST, .tail.jsonl AFTER, + Retention Cap)
// ---------------------------------------------------------------------------

void test_crash_report(const std::filesystem::path& exe_path)
{
    ScopedTempDir tmp("baas_host_crash");
    const std::filesystem::path dump_dir = tmp.path() / "crash";

#ifdef _WIN32
    SpawnedProcess probe = spawn_win_process(
            exe_path,
            {"--child-crash-probe", baas::BAASTextUtil::path_to_utf8(dump_dir)},
            {}
    );
    REQUIRE(WaitForSingleObject(probe.process, 10000) == WAIT_OBJECT_0,
            "Crash probe child did not exit in time");
    DWORD code = 0;
    GetExitCodeProcess(probe.process, &code);
    REQUIRE(code == 0xE0424141U, "Expected synthetic SEH exception exit code 0xE0424141");

    std::vector<std::filesystem::path> dmps;
    for (const auto& entry : std::filesystem::directory_iterator(dump_dir)) {
        if (entry.is_regular_file() && entry.path().extension() == ".dmp") {
            dmps.push_back(entry.path());
        }
    }
    REQUIRE(dmps.size() == 1, "Expected exactly 1 .dmp file from crash probe");
    const std::string dmp_bytes = read_file_bytes(dmps[0]);
    REQUIRE(dmp_bytes.size() >= 4 && dmp_bytes.substr(0, 4) == "MDMP",
            "Minidump must start with MDMP signature");

    std::filesystem::path tail_path = dmps[0];
    tail_path.replace_extension(".tail.jsonl");
    REQUIRE(std::filesystem::is_regular_file(tail_path),
            "Expected <dump_base>.tail.jsonl written after .dmp");
    REQUIRE(std::filesystem::last_write_time(tail_path) >=
                    std::filesystem::last_write_time(dmps[0]),
            ".tail.jsonl must be written strictly AFTER .dmp completes");

    const std::string tail_text = read_file_bytes(tail_path);
    REQUIRE(tail_text.find("crash.probe.sentinel") != std::string::npos &&
                    tail_text.find("before_seh_fault") != std::string::npos,
            ".tail.jsonl must contain ringbuffer log entries flushed after dump");
#else
    const pid_t pid = spawn_posix_process(
            exe_path,
            {"--child-crash-probe", baas::BAASTextUtil::path_to_utf8(dump_dir)}
    );
    int st = 0;
    REQUIRE(::waitpid(pid, &st, 0) == pid, "waitpid on crash probe failed");
    REQUIRE(WIFEXITED(st) && WEXITSTATUS(st) == 128 + SIGABRT,
            "POSIX crash probe must exit with 128 + SIGABRT");
#endif

    // Verify .dmp retention cap prunes excess dumps (and paired .tail.jsonl files).
    const std::filesystem::path prune_dir = tmp.path() / "prune_test";
    std::filesystem::create_directories(prune_dir);
    const auto base_time = std::filesystem::file_time_type::clock::now() - std::chrono::minutes(30);
    for (int i = 0; i < 10; ++i) {
        const std::string stem = "dump_" + std::to_string(100 + i);
        const std::filesystem::path dmp = prune_dir / (stem + ".dmp");
        const std::filesystem::path tail = prune_dir / (stem + ".tail.jsonl");
        write_file_bytes(dmp, "MDMP");
        write_file_bytes(tail, "{\"event\":\"x\"}\n");
        std::filesystem::last_write_time(dmp, base_time + std::chrono::seconds(i * 10));
    }

    const std::size_t pruned = baas::BAASCrashReport::prune_old_dumps(prune_dir, 3);
    REQUIRE(pruned == 7, "Expected 7 excess .dmp files pruned when cap=3");

    std::size_t remaining_dmps = 0;
    std::size_t remaining_tails = 0;
    for (const auto& entry : std::filesystem::directory_iterator(prune_dir)) {
        if (entry.path().extension() == ".dmp") {
            ++remaining_dmps;
        } else if (entry.path().extension() == ".jsonl") {
            ++remaining_tails;
        }
    }
    REQUIRE(remaining_dmps == 3 && remaining_tails == 3,
            "Exactly 3 newest .dmp and paired .tail.jsonl files must remain");
    REQUIRE(std::filesystem::exists(prune_dir / "dump_109.dmp") &&
                    std::filesystem::exists(prune_dir / "dump_108.dmp") &&
                    std::filesystem::exists(prune_dir / "dump_107.dmp") &&
                    !std::filesystem::exists(prune_dir / "dump_100.dmp"),
            "Retention must keep the 3 newest dumps and remove oldest");
}

// ---------------------------------------------------------------------------
// Test 7: BAASOcrRuntimeSettings Pure Read-Only & Zero Write-to-Disk
// ---------------------------------------------------------------------------

void test_ocr_runtime_settings_readonly()
{
    ScopedTempDir tmp("baas_host_ocr_settings");
    const std::filesystem::path cfg_dir = tmp.path() / "config";
    const std::filesystem::path res_dir = tmp.path() / "resource";
    std::filesystem::create_directories(cfg_dir);
    std::filesystem::create_directories(res_dir);

    const std::filesystem::path file = cfg_dir / "global_setting.json";
    const std::string raw_json =
            "{\n"
            "  \"ocr\": {\n"
            "    \"gpu_id\": 1,\n"
            "    \"num_thread\": 6,\n"
            "    \"enable_cpu_memory_arena\": true,\n"
            "    \"server\": {\n"
            "      \"host\": \"127.0.0.1\",\n"
            "      \"port\": 2345\n"
            "    }\n"
            "  },\n"
            "  \"log\": {\n"
            "    \"flush_interval\": 500\n"
            "  },\n"
            "  \"unknown_extra_section\": {\"keep_me\": [1, 2, 3]}\n"
            "}";
    write_file_bytes(file, raw_json);
    const auto mtime_before = std::filesystem::last_write_time(file);
    const auto size_before = std::filesystem::file_size(file);

    const baas::BAASOcrRuntimeSettings loaded = baas::BAASOcrRuntimeSettings::load_from_file(file);
    REQUIRE(loaded.loaded_from_file, "loaded_from_file must be true");
    REQUIRE(loaded.gpu_id == 1, "gpu_id mismatch");
    REQUIRE(loaded.num_thread == 6, "num_thread mismatch");
    REQUIRE(loaded.enable_cpu_memory_arena == true, "enable_cpu_memory_arena mismatch");
    REQUIRE(loaded.server.host == "127.0.0.1" && loaded.server.port == 2345, "server mismatch");
    REQUIRE(loaded.log_flush_interval_ms == 500, "log_flush_interval_ms mismatch");

    // Verify file bytes, size, and mtime are 100% UNCHANGED (zero disk mutation).
    REQUIRE(std::filesystem::last_write_time(file) == mtime_before, "File mtime must be unchanged");
    REQUIRE(std::filesystem::file_size(file) == size_before, "File size must be unchanged");
    REQUIRE(read_file_bytes(file) == raw_json, "File bytes must be 100% unchanged");

    // Verify missing file returns exact defaults and creates zero files on disk.
    const std::filesystem::path missing_root = tmp.path() / "missing_project";
    baas::RuntimePaths empty_paths;
    empty_paths.config_dir = missing_root / "config";
    empty_paths.resource_dir = missing_root / "resource";
    const baas::BAASOcrRuntimeSettings defaults =
            baas::BAASOcrRuntimeSettings::load_from_paths(empty_paths);
    REQUIRE(!defaults.loaded_from_file && defaults.gpu_id == -1 && defaults.num_thread == 4 &&
                    !defaults.enable_cpu_memory_arena && defaults.server.port == 1145,
            "Missing global_setting.json must yield exact defaults");
    REQUIRE(!std::filesystem::exists(missing_root),
            "Loading missing settings must create ZERO directories or files");

    // Verify 64-bit overflowing integers do not wrap into valid port/thread ranges.
    const baas::BAASOcrRuntimeSettings overflowed = baas::BAASOcrRuntimeSettings::load_from_json_string(
            R"({"ocr":{"num_thread":4294967304,"server":{"port":4294969590}}})"
    );
    REQUIRE(overflowed.num_thread == 4 && overflowed.server.port == 1145,
            "Overflowing 64-bit JSON integers must fall back to defaults instead of wrapping");
}

// ---------------------------------------------------------------------------
// Test 8: BAASAppHost Deterministic Reverse Teardown Order
// ---------------------------------------------------------------------------

void test_app_host_deterministic_teardown_order()
{
    ScopedTempDir tmp("baas_host_teardown");
    const std::filesystem::path log_dir = tmp.path() / "logs";
    const std::filesystem::path crash_dir = tmp.path() / "crash";
    const std::filesystem::path lock_file = tmp.path() / "runtime" / "app.runtime.json";

#ifdef _WIN32
    WinPipe in_pipe(false, false);
    WinPipe out_pipe(false, false);
    const std::intptr_t in_h = reinterpret_cast<std::intptr_t>(in_pipe.read_end);
    const std::intptr_t out_h = reinterpret_cast<std::intptr_t>(out_pipe.write_end);
#else
    PosixPipe in_pipe(false, false);
    PosixPipe out_pipe(false, false);
    const std::intptr_t in_h = static_cast<std::intptr_t>(in_pipe.read_fd);
    const std::intptr_t out_h = static_cast<std::intptr_t>(out_pipe.write_fd);
#endif

    baas::BAASAppHostConfig cfg;
    cfg.role = "teardown_test";
    cfg.project_dir = tmp.path();
    cfg.enable_logging = true;
    cfg.log_config.mode = baas::BAASLogMode::FILE_ONLY;
    cfg.log_config.log_dir = log_dir;
    cfg.log_config.default_level = baas::BAASLogLevel::INFO;
    cfg.enable_crash_report = true;
    cfg.crash_report_config.dump_dir = crash_dir;
    cfg.enable_instance_lock = true;
    cfg.instance_lock_file = lock_file;
    cfg.enable_process_control = true;
    cfg.process_control_config.handle_os_signals = false;
    cfg.enable_control_channel = true;
    cfg.control_channel_config.mode = baas::BAASControlTransportMode::INHERITED_HANDLES;
    cfg.control_channel_config.in_handle = in_h;
    cfg.control_channel_config.out_handle = out_h;
    cfg.control_channel_config.take_handle_ownership = false;
    cfg.load_ocr_runtime_settings = true;

    baas::BAASAppHost host(std::move(cfg));
    host.instance_lock().publish_json({{"role", "teardown_test"}, {"event", "ready"}});

    std::vector<std::string> order;
    const auto td_log = baas::baas_get_logger("host.teardown_test");

    host.register_shutdown_hook("first", [&]() {
        REQUIRE(!host.control_channel()->is_running(),
                "ControlChannel must already be stopped before shutdown hooks");
        REQUIRE(host.process_control().is_stopping(),
                "ProcessControl must already be stopped before shutdown hooks");
        REQUIRE(host.has_instance_lock(),
                "InstanceLock must still be held during shutdown hooks");
        REQUIRE(host.crash_report().is_installed(),
                "CrashReport must still be installed during shutdown hooks");
        REQUIRE(baas::BAASLogSystem::is_initialized(),
                "BAASLogSystem must still be alive during shutdown hooks");
        BAAS_LOG_INFO(td_log, "teardown.hook", "name", "first");
        order.push_back("first");
    });

    host.register_shutdown_hook("second", [&]() {
        REQUIRE(host.crash_report().is_installed(),
                "CrashReport must still be installed during second hook");
        REQUIRE(baas::BAASLogSystem::is_initialized(),
                "BAASLogSystem must still be alive during second hook");
        BAAS_LOG_INFO(td_log, "teardown.hook", "name", "second");
        order.push_back("second");
    });

    const std::filesystem::path log_file = baas::BAASLogSystem::current_log_file();
    host.shutdown();

    REQUIRE(order.size() == 2 && order[0] == "second" && order[1] == "first",
            "Shutdown hooks must run in strict LIFO order");
    REQUIRE(!host.has_instance_lock(), "Instance lock must be released after shutdown");
    REQUIRE(!host.crash_report().is_installed(), "CrashReport must be uninstalled after shutdown");
    REQUIRE(!baas::BAASLogSystem::is_initialized(), "BAASLogSystem must be shut down after shutdown");

    // Verify lock is genuinely released and log hooks were flushed before BAASLogSystem::shutdown().
    {
        baas::BAASRuntimeInstanceLock reacquired(lock_file, {"teardown_test", "ready", 16384});
        REQUIRE(reacquired.is_locked(), "Lock must be re-acquirable immediately after host.shutdown()");
    }
    const std::string log_content = read_file_bytes(log_file);
    REQUIRE(log_content.find("\"name\":\"second\"") != std::string::npos &&
                    log_content.find("\"name\":\"first\"") != std::string::npos,
            "Logs emitted inside shutdown hooks must be flushed before BAASLogSystem::shutdown()");

    // Verify shutdown() idempotency and clean re-start() with empty project_dir auto-resolution.
    host.shutdown();
    REQUIRE(order.size() == 2, "Second shutdown() must be an idempotent no-op");

    baas::BAASAppHostConfig restart_cfg;
    restart_cfg.role = "restarted";
    restart_cfg.project_dir.clear();
    restart_cfg.init_winsock = false;
    host.start(std::move(restart_cfg));
    REQUIRE(host.is_running() && !host.control_token()->is_cancelled(),
            "Re-started BAASAppHost must have a fresh uncancelled control token");
    REQUIRE(!host.ocr_runtime_settings().has_value() && host.control_channel() == nullptr,
            "Re-started BAASAppHost must not retain stale ocr_settings or control_channel");
    const baas::RuntimePaths expected_paths =
            baas::RuntimePaths::from_project_dir(baas::RuntimePaths::resolve_project_dir({}));
    REQUIRE(host.paths().project_dir == expected_paths.project_dir,
            "Empty project_dir must resolve via RuntimePaths::resolve_project_dir");
    host.shutdown();
}

} // namespace

int main(int argc, char** argv)
{
    try {
        const std::filesystem::path exe_path = current_executable_path(argc > 0 ? argv[0] : "");
        if (argc >= 2) {
            const std::string mode = argv[1];
            if (mode == "--child-sleep") {
                return run_child_sleep(argc, argv);
            }
            if (mode == "--child-control-echo") {
                return run_child_control_echo(argc, argv, exe_path);
            }
            if (mode == "--child-watchdog-parent") {
                return run_child_watchdog_parent(argc, argv, exe_path);
            }
            if (mode == "--child-watchdog-child") {
                return run_child_watchdog_child(argc, argv);
            }
            if (mode == "--child-crash-probe") {
                return run_child_crash_probe(argc, argv);
            }
            if (mode == "--child-guarded-stdio") {
                return run_child_guarded_stdio();
            }
        }

        test_two_process_inherited_control_channel(exe_path);
        std::cout << "[PASS] two_process_inherited_control_channel\n";

        test_guarded_stdio_isolates_stray_stdout(exe_path);
        std::cout << "[PASS] guarded_stdio_isolates_stray_stdout\n";

        test_codec_cancel_latency_p2_coalescing_and_legacy();
        std::cout << "[PASS] codec_cancel_latency_p2_coalescing_and_legacy\n";

        test_parent_kill_watchdog(exe_path);
        std::cout << "[PASS] parent_kill_watchdog\n";

        test_battle_control_token_and_cancelled_error();
        std::cout << "[PASS] battle_control_token_and_cancelled_error\n";

        test_runtime_instance_lock();
        std::cout << "[PASS] runtime_instance_lock\n";

        test_crash_report(exe_path);
        std::cout << "[PASS] crash_report\n";

        test_ocr_runtime_settings_readonly();
        std::cout << "[PASS] ocr_runtime_settings_readonly\n";

        test_app_host_deterministic_teardown_order();
        std::cout << "[PASS] app_host_deterministic_teardown_order\n";

        std::cout << "ALL BAASAppHostTest SUBTESTS PASSED (9/9)\n";
        return 0;
    } catch (const std::exception& err) {
        std::cerr << "[FAIL] " << err.what() << "\n";
        return 1;
    }
}
