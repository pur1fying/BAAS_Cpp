#include "utils/BAASSystemUtil.h"
#include "utils/BAASTextUtil.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>
#else
#include <cerrno>
#include <csignal>
#include <unistd.h>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <random>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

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

#ifdef _WIN32
class ScopedWinPathPrefix {
public:
    explicit ScopedWinPathPrefix(const std::filesystem::path& dir)
    {
        const DWORD len = GetEnvironmentVariableW(L"PATH", nullptr, 0);
        if (len > 0) {
            old_path_.resize(len - 1);
            GetEnvironmentVariableW(L"PATH", old_path_.data(), len);
            had_old_ = true;
        }
        const std::wstring next = dir.native() + L";" + old_path_;
        SetEnvironmentVariableW(L"PATH", next.c_str());
    }

    ~ScopedWinPathPrefix()
    {
        SetEnvironmentVariableW(L"PATH", had_old_ ? old_path_.c_str() : nullptr);
    }

    ScopedWinPathPrefix(const ScopedWinPathPrefix&) = delete;
    ScopedWinPathPrefix& operator=(const ScopedWinPathPrefix&) = delete;

private:
    std::wstring old_path_;
    bool had_old_ = false;
};
#endif

std::filesystem::path current_executable_path(const char* argv0)
{
#ifdef _WIN32
    (void)argv0;
    std::vector<wchar_t> buf(32768);
    const DWORD n = GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
    REQUIRE(n > 0 && n < buf.size(), "GetModuleFileNameW failed");
    return std::filesystem::path(std::wstring(buf.data(), n));
#else
    std::error_code ec;
    auto p = std::filesystem::read_symlink("/proc/self/exe", ec);
    if (!ec && !p.empty()) {
        return p;
    }
    return std::filesystem::absolute(argv0);
#endif
}

std::vector<std::string> collect_utf8_argv(
        int argc,
        char** argv
)
{
    std::vector<std::string> out;
#ifdef _WIN32
    (void)argc;
    (void)argv;
    int wargc = 0;
    LPWSTR* wargv = CommandLineToArgvW(GetCommandLineW(), &wargc);
    if (wargv != nullptr) {
        out.reserve(static_cast<std::size_t>(wargc));
        for (int i = 0; i < wargc; ++i) {
            const std::wstring w(wargv[i]);
            const std::u16string u16(w.begin(), w.end());
            std::string utf8;
            (void)baas::BAASTextUtil::utf16le_to_utf8(u16, utf8);
            out.push_back(std::move(utf8));
        }
        LocalFree(wargv);
    }
#else
    out.reserve(static_cast<std::size_t>(argc));
    for (int i = 0; i < argc; ++i) {
        out.emplace_back(argv[i] != nullptr ? argv[i] : "");
    }
#endif
    return out;
}

bool wait_for_pid_dead(
        std::uint64_t pid,
        int max_wait_ms
)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(max_wait_ms);
    for (;;) {
#ifdef _WIN32
        HANDLE h = OpenProcess(SYNCHRONIZE, FALSE, static_cast<DWORD>(pid));
        if (h == nullptr) {
            return true;
        }
        const DWORD rc = WaitForSingleObject(h, 25);
        CloseHandle(h);
        if (rc == WAIT_OBJECT_0) {
            return true;
        }
#else
        if (::kill(static_cast<pid_t>(pid), 0) != 0 && errno == ESRCH) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
#endif
        if (std::chrono::steady_clock::now() >= deadline) {
            return false;
        }
    }
}

int run_child_mode(const std::vector<std::string>& args)
{
    const std::string& mode = args[1];
    if (mode == "--child-echo") {
        for (std::size_t i = 2; i < args.size(); ++i) {
            std::cout << "ARG[" << (i - 2) << "]=" << args[i] << '\n';
        }
        std::cerr << "STDERR_OK\n";
        return 0;
    }
    if (mode == "--child-exit") {
        return args.size() >= 3 ? std::stoi(args[2]) : 0;
    }
    if (mode == "--child-sleep") {
        const int ms = args.size() >= 3 ? std::stoi(args[2]) : 1000;
        std::this_thread::sleep_for(std::chrono::milliseconds(ms));
        std::cout << "AWAKE\n";
        return 0;
    }
    if (mode == "--child-large") {
        const std::size_t n =
                args.size() >= 3 ? static_cast<std::size_t>(std::stoull(args[2])) : 65536;
        const std::string chunk_out(16384, 'O');
        const std::string chunk_err(16384, 'E');
        std::size_t written = 0;
        while (written < n) {
            const std::size_t step = (std::min)(chunk_out.size(), n - written);
            std::cout.write(chunk_out.data(), static_cast<std::streamsize>(step));
            std::cerr.write(chunk_err.data(), static_cast<std::streamsize>(step));
            written += step;
        }
        std::cout.flush();
        std::cerr.flush();
        return 0;
    }
    if (mode == "--child-stdout-only") {
        const std::size_t n =
                args.size() >= 3 ? static_cast<std::size_t>(std::stoull(args[2])) : 65536;
        const std::string chunk(16384, 'S');
        std::size_t written = 0;
        while (written < n) {
            const std::size_t step = (std::min)(chunk.size(), n - written);
            std::cout.write(chunk.data(), static_cast<std::streamsize>(step));
            written += step;
        }
        std::cout.flush();
        return 0;
    }
    if (mode == "--child-binary-nul") {
        const char payload[] = {'A', '\0', 'B', '\0', 'C'};
        std::cout.write(payload, sizeof(payload));
        std::cout.flush();
        return 0;
    }
    if (mode == "--child-cwd") {
        std::cout << baas::BAASTextUtil::path_to_utf8(std::filesystem::current_path()) << '\n';
        return 0;
    }
    if (mode == "--child-run-uncaptured") {
        const std::filesystem::path self_exe = current_executable_path(args[0].c_str());
        baas::BAASProcessOptions opts;
        opts.capture_stdout = false;
        opts.capture_stderr = false;
        const auto res = baas::BAASSystemUtil::run_process(
                self_exe, {"--child-echo", "MUST_NOT_LEAK_TO_PARENT"}, opts
        );
        return res.ok() ? 0 : 11;
    }
    if (mode == "--child-spawn-sleeper") {
        // Spawn a grandchild inheriting our stdout/stderr pipes, print its PID, then exit immediately.
        const std::filesystem::path self_exe = current_executable_path(args[0].c_str());
#ifdef _WIN32
        std::wstring cmd = baas::BAASSystemUtil::quote_windows_arg(self_exe.wstring()) +
                           L" --child-sleep 10000";
        std::vector<wchar_t> buf(cmd.begin(), cmd.end());
        buf.push_back(L'\0');
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        PROCESS_INFORMATION pi{};
        if (!CreateProcessW(
                    self_exe.c_str(), buf.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW,
                    nullptr, nullptr, &si, &pi
            )) {
            return 12;
        }
        std::cout << "GRANDCHILD_PID=" << static_cast<std::uint64_t>(pi.dwProcessId) << '\n';
        std::cout.flush();
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        return 0;
#else
        const pid_t gp = ::fork();
        if (gp == 0) {
            std::string exe = self_exe.native();
            std::string arg1 = "--child-sleep";
            std::string arg2 = "10000";
            char* argv_child[] = {exe.data(), arg1.data(), arg2.data(), nullptr};
            ::execv(exe.c_str(), argv_child);
            ::_exit(127);
        }
        if (gp > 0) {
            std::cout << "GRANDCHILD_PID=" << static_cast<std::uint64_t>(gp) << '\n';
            std::cout.flush();
            return 0;
        }
        return 12;
#endif
    }
#ifdef _WIN32
    if (mode == "--child-check-handle" && args.size() >= 3) {
        const auto raw_val = static_cast<std::uintptr_t>(std::stoull(args[2]));
        HANDLE h = reinterpret_cast<HANDLE>(raw_val);
        // Verify actual kernel-object inheritance (not merely a coincidental numeric handle slot
        // reused by ntdll/CRT in the child process) by peeking the parent's magic pipe sentinel.
        char peek_buf[32]{};
        DWORD bytes_read = 0;
        DWORD total_avail = 0;
        const BOOL peeked = PeekNamedPipe(
                h,
                peek_buf,
                static_cast<DWORD>(sizeof(peek_buf)),
                &bytes_read,
                &total_avail,
                nullptr
        );
        const bool inherited =
                peeked &&
                std::string_view(peek_buf, bytes_read).find("BAAS_CANARY_PIPE") != std::string_view::npos;
        std::cout << "INHERITED=" << (inherited ? 1 : 0) << '\n';
        return 0;
    }
#endif
    return 99;
}

void test_quote_windows_arg_rules()
{
    REQUIRE(baas::BAASSystemUtil::quote_windows_arg(L"") == L"\"\"",
            "Empty arg must quote to \"\"");
    REQUIRE(baas::BAASSystemUtil::quote_windows_arg(L"simple") == L"simple",
            "Plain arg without whitespace/quotes stays unquoted");
    REQUIRE(baas::BAASSystemUtil::quote_windows_arg(L"two words") == L"\"two words\"",
            "Whitespace arg must be quoted");
    REQUIRE(baas::BAASSystemUtil::quote_windows_arg(L"C:\\Program Files\\App\\") ==
                    L"\"C:\\Program Files\\App\\\\\"",
            "Trailing backslash inside quoted arg must be doubled");
    REQUIRE(baas::BAASSystemUtil::quote_windows_arg(L"a\\\"b") == L"\"a\\\\\\\"b\"",
            "Backslashes immediately before quote must be doubled plus escape");
}

void test_shell_injection_immunity_and_unicode_args(const std::filesystem::path& self_exe)
{
    const std::vector<std::string> hostile_args = {
            "--child-echo",
            "safe & echo INJECTED_AMP",
            "$(echo INJECTED_SUBSHELL)",
            "pipe|redir>file<in",
            "quotes \"inside\" and 'single'",
            "trailing\\backslash\\",
            "C:\\dir with spaces\\sub\\",
            "中文参数_测试🚀"
    };

    const baas::BAASProcessResult res = baas::BAASSystemUtil::run_process(self_exe, hostile_args);
    REQUIRE(res.ok(), "Shell-free echo child must succeed: " + res.error_message);
    REQUIRE(res.stderr_text.find("STDERR_OK") != std::string::npos,
            "Stderr capture must receive child stderr");

    std::vector<std::string> lines;
    std::istringstream iss(res.stdout_text);
    std::string line;
    while (std::getline(iss, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        lines.push_back(std::move(line));
    }

    REQUIRE(lines.size() == hostile_args.size() - 1,
            "Child must receive exact argument count without shell splitting");
    for (std::size_t i = 1; i < hostile_args.size(); ++i) {
        const std::string expected = "ARG[" + std::to_string(i - 1) + "]=" + hostile_args[i];
        REQUIRE(lines[i - 1] == expected,
                "Argument mismatch at index " + std::to_string(i - 1) + ": got " + lines[i - 1]);
    }
}

void test_cve_2024_24576_batch_and_embedded_nul_rejection(const std::filesystem::path& self_exe)
{
    // 1. Embedded NUL rejection in executable, working_directory, and args (INFRA-BUG-02).
    {
        const std::string nul_arg("prefix\0tail", 11);
        const auto res = baas::BAASSystemUtil::run_process(
                self_exe, {"--child-echo", nul_arg, "subsequent_arg"}
        );
        REQUIRE(!res.launched && !res.ok() && !res.error_message.empty(),
                "run_process must reject embedded NUL in args");
    }
    {
        auto bad_exe_native = self_exe.native();
        bad_exe_native.push_back(std::filesystem::path::value_type{0});
        bad_exe_native.push_back(std::filesystem::path::value_type{'x'});
        const auto res = baas::BAASSystemUtil::run_process(std::filesystem::path(bad_exe_native));
        REQUIRE(!res.launched && !res.ok() && !res.error_message.empty(),
                "run_process must reject embedded NUL in executable path");
    }
    {
        ScopedTempDir tmp("baas_sys_nul_cwd");
        auto bad_cwd_native = tmp.path().native();
        bad_cwd_native.push_back(std::filesystem::path::value_type{0});
        bad_cwd_native.push_back(std::filesystem::path::value_type{'y'});
        baas::BAASProcessOptions opts;
        opts.working_directory = std::filesystem::path(bad_cwd_native);
        const auto res = baas::BAASSystemUtil::run_process(self_exe, {"--child-cwd"}, opts);
        REQUIRE(!res.launched && !res.ok() && !res.error_message.empty(),
                "run_process must reject embedded NUL in working_directory");
    }

#ifdef _WIN32
    // 2. CVE-2024-24576 ("BatBadBut"): .bat/.cmd targets must be rejected via both full path & PATH.
    ScopedTempDir tmp("baas_sys_batbadbut");
    const std::filesystem::path canary = tmp.path() / "pwned_canary.txt";
    const std::string payload = "a\"&echo PWNED>\"" + baas::BAASTextUtil::path_to_utf8(canary) + "\"";

    const std::filesystem::path bat_file = tmp.path() / "baas_inert_probe_bat.bat";
    const std::filesystem::path cmd_file = tmp.path() / "baas_inert_probe_cmd.CMD";
    {
        std::ofstream ofs(bat_file);
        ofs << "@rem inert batch file\r\n";
    }
    {
        std::ofstream ofs(cmd_file);
        ofs << "@rem inert cmd file\r\n";
    }

    const std::vector<std::filesystem::path> direct_targets = {
            bat_file,
            cmd_file,
            std::filesystem::path(bat_file.native() + L"."),
            std::filesystem::path(bat_file.native() + L" "),
            std::filesystem::path(bat_file.native() + L"::$DATA")
    };
    for (const auto& target : direct_targets) {
        const auto res = baas::BAASSystemUtil::run_process(target, {payload});
        REQUIRE(!res.launched && !res.ok() && !res.error_message.empty(),
                "Direct .bat/.cmd target must be rejected (CVE-2024-24576)");
        REQUIRE(!std::filesystem::exists(canary),
                "Rejected batch target must never execute shell payload");
    }

    // CORE-S15-P1-01: Drive-relative batch paths (e.g. "C:evil.bat") AND NTFS ADS streams ending
    // in .bat/.cmd (e.g. "foo:bar.bat", "foo:bar.cmd", "foo:bar.bat .", "C:foo:bar.bat") must all
    // be rejected.
    {
        const std::filesystem::path ads_host = tmp.path() / "ads_host";
        {
            std::ofstream ofs(ads_host);
            ofs << "host";
        }
        for (const wchar_t* stream : {L":bar.bat", L":bar.cmd"}) {
            std::ofstream s(std::filesystem::path(ads_host.native() + stream));
            s << "@rem inert ads batch\r\n";
        }

        const std::vector<std::filesystem::path> ads_direct_targets = {
                std::filesystem::path(ads_host.native() + L":bar.bat"),
                std::filesystem::path(ads_host.native() + L":bar.cmd"),
                std::filesystem::path(ads_host.native() + L":bar.bat ."),
                std::filesystem::path(ads_host.native() + L":bar.bat:$DATA"),
                std::filesystem::path(L".\\ads_host:bar.bat"),
                std::filesystem::path(L"ads_host:bar.bat")
        };
        baas::BAASProcessOptions cwd_opts;
        cwd_opts.working_directory = tmp.path();
        for (const auto& target : ads_direct_targets) {
            const auto res = baas::BAASSystemUtil::run_process(target, {payload}, cwd_opts);
            REQUIRE(!res.launched && !res.ok() && !res.error_message.empty(),
                    "NTFS ADS .bat/.cmd stream target must be rejected (CORE-S15-P1-01)");
            REQUIRE(!std::filesystem::exists(canary),
                    "Rejected ADS batch target must never execute shell payload");
        }

        const std::wstring drive_prefix = tmp.path().root_name().native();
        if (drive_prefix.size() == 2 && drive_prefix[1] == L':') {
            const std::vector<std::filesystem::path> drive_rel_targets = {
                    std::filesystem::path(drive_prefix + L"baas_inert_probe_bat.bat"),
                    std::filesystem::path(drive_prefix + L"baas_inert_probe_cmd.CMD"),
                    std::filesystem::path(drive_prefix + L"baas_inert_probe_bat.bat::$DATA"),
                    std::filesystem::path(drive_prefix + L"baas_inert_probe_bat.bat ."),
                    std::filesystem::path(drive_prefix + L"ads_host:bar.bat"),
                    std::filesystem::path(drive_prefix + L"ads_host:bar.cmd")
            };
            for (const auto& target : drive_rel_targets) {
                const auto res = baas::BAASSystemUtil::run_process(target, {payload}, cwd_opts);
                REQUIRE(!res.launched && !res.ok() && !res.error_message.empty(),
                        "Drive-relative .bat/.cmd target must be rejected (CORE-S15-P1-01)");
                REQUIRE(!std::filesystem::exists(canary),
                        "Rejected drive-relative batch target must never execute shell payload");
            }
        }
    }

    {
        ScopedWinPathPrefix path_guard(tmp.path());
        for (const char* bare : {"baas_inert_probe_bat.bat", "baas_inert_probe_bat",
                                 "baas_inert_probe_cmd.CMD", "baas_inert_probe_cmd"}) {
            const auto res = baas::BAASSystemUtil::run_process(std::filesystem::path(bare), {payload});
            REQUIRE(!res.launched && !res.ok() && !res.error_message.empty(),
                    std::string("PATH-resolved batch target must be rejected: ") + bare);
            REQUIRE(!std::filesystem::exists(canary),
                    "Rejected PATH batch target must never execute shell payload");
        }
    }

    // Verify SearchPathW bare-name resolution works for legitimate native .exe targets
    // (including dotted stems like "my.tool" -> "my.tool.exe", CORE-S15-P2-02).
    {
        ScopedWinPathPrefix exe_path_guard(self_exe.parent_path());
        const auto by_filename = baas::BAASSystemUtil::run_process(
                self_exe.filename(), {"--child-exit", "0"}
        );
        REQUIRE(by_filename.ok(), "PATH-resolved .exe by filename must succeed: " + by_filename.error_message);
        const auto by_stem = baas::BAASSystemUtil::run_process(
                self_exe.stem(), {"--child-exit", "0"}
        );
        REQUIRE(by_stem.ok(), "PATH-resolved .exe by extensionless stem must succeed: " + by_stem.error_message);
    }
    {
        const std::filesystem::path dotted_exe = tmp.path() / "baas.dotted.probe.exe";
        std::filesystem::copy_file(self_exe, dotted_exe, std::filesystem::copy_options::overwrite_existing);
        ScopedWinPathPrefix dotted_path_guard(tmp.path());
        const auto by_dotted_stem = baas::BAASSystemUtil::run_process(
                std::filesystem::path("baas.dotted.probe"), {"--child-exit", "0"}
        );
        REQUIRE(by_dotted_stem.ok(),
                "PATH-resolved dotted .exe without .exe suffix must succeed: " +
                        by_dotted_stem.error_message);
    }
#endif
}

void test_exit_codes_timeout_pipes_and_isolation(const std::filesystem::path& self_exe)
{
    // Non-zero exit code.
    {
        const auto res = baas::BAASSystemUtil::run_process(self_exe, {"--child-exit", "42"});
        REQUIRE(res.launched && !res.timed_out && !res.ok() && res.exit_code == 42,
                "Must capture exact non-zero exit code 42");
    }

    // Timeout kills child cleanly and leaves exit_code == -1 (INFRA-BUG-14).
    {
        baas::BAASProcessOptions opts;
        opts.timeout_ms = 150;
        const auto start = std::chrono::steady_clock::now();
        const auto res = baas::BAASSystemUtil::run_process(self_exe, {"--child-sleep", "5000"}, opts);
        const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - start
        ).count();
        REQUIRE(res.launched && res.timed_out && !res.ok() && res.exit_code == -1,
                "Sleeping child timeout must set timed_out=true and exit_code=-1");
        REQUIRE(elapsed_ms < 2500, "Timeout must terminate child promptly");
    }

    // 6 MiB concurrent stdout + 6 MiB stderr flood capped cleanly at default 4 MiB with zero deadlock.
    {
        constexpr std::size_t kFloodBytes = 6U * 1024U * 1024U;
        constexpr std::size_t kDefaultCap = 4U * 1024U * 1024U;
        const auto res = baas::BAASSystemUtil::run_process(
                self_exe, {"--child-large", std::to_string(kFloodBytes)}
        );
        REQUIRE(res.ok(), "6 MiB x 2 concurrent pipe flood must succeed without deadlocking");
        REQUIRE(res.stdout_text.size() == kDefaultCap && res.stderr_text.size() == kDefaultCap,
                "6 MiB x 2 pipe flood must cap cleanly at default 4 MiB per stream");
        REQUIRE(res.stdout_text.front() == 'O' && res.stdout_text.back() == 'O' &&
                        res.stderr_text.front() == 'E' && res.stderr_text.back() == 'E',
                "Captured pipe flood bytes must remain intact");
    }

    // Bounded max_output_bytes == 0 and small cap still drain pipes without deadlocking.
    {
        baas::BAASProcessOptions opts;
        opts.max_output_bytes = 0;
        const auto res = baas::BAASSystemUtil::run_process(self_exe, {"--child-large", "65536"}, opts);
        REQUIRE(res.ok() && res.stdout_text.empty() && res.stderr_text.empty(),
                "max_output_bytes=0 must drain pipe cleanly and capture 0 bytes");
    }

    // Single-stream unbounded capture (exercises 0-thread Win32 fast path).
    {
        baas::BAASProcessOptions opts;
        opts.capture_stdout = true;
        opts.capture_stderr = false;
        opts.timeout_ms = 0;
        const auto res = baas::BAASSystemUtil::run_process(
                self_exe, {"--child-stdout-only", "262144"}, opts
        );
        REQUIRE(res.ok() && res.stdout_text.size() == 262144 && res.stderr_text.empty(),
                "Single-stream unbounded capture must read exact 256 KiB cleanly");
    }

    // Binary stdout containing embedded NUL bytes must be preserved losslessly.
    {
        const auto res = baas::BAASSystemUtil::run_process(self_exe, {"--child-binary-nul"});
        REQUIRE(res.ok() && res.stdout_text == std::string("A\0B\0C", 5),
                "Binary stdout with embedded NUL bytes must be captured verbatim");
    }

    // Working directory propagation.
    {
        ScopedTempDir tmp("baas_sys_cwd");
        baas::BAASProcessOptions opts;
        opts.working_directory = tmp.path();
        const auto res = baas::BAASSystemUtil::run_process(self_exe, {"--child-cwd"}, opts);
        REQUIRE(res.ok(), "Child with explicit working_directory must succeed");
        std::string reported = res.stdout_text;
        while (!reported.empty() && (reported.back() == '\r' || reported.back() == '\n')) {
            reported.pop_back();
        }
        std::error_code ec;
        REQUIRE(std::filesystem::equivalent(
                        baas::BAASTextUtil::utf8_to_path(reported), tmp.path(), ec) && !ec,
                "Child process working directory must match options.working_directory");
    }

    // Missing executable fails gracefully.
    {
        const auto res = baas::BAASSystemUtil::run_process(
                std::filesystem::path("definitely_nonexistent_baas_binary_xyz_12345")
        );
        REQUIRE(!res.launched && !res.ok() && !res.error_message.empty(),
                "Non-existent executable must return launched=false with error message");
    }

    // Uncaptured child (capture_stdout=false, capture_stderr=false) leaks 0 bytes to parent streams.
    {
        const auto res = baas::BAASSystemUtil::run_process(self_exe, {"--child-run-uncaptured"});
        REQUIRE(res.ok(), "Uncaptured wrapper child must exit 0");
        REQUIRE(res.stdout_text.empty() && res.stderr_text.empty(),
                "Uncaptured child must redirect stdout/stderr to NUL and leak 0 bytes to parent");
    }

    // Grandchild holding pipe write ends open after direct child exits must be killed & verified dead.
    {
        baas::BAASProcessOptions opts;
        opts.timeout_ms = 250;
        const auto start = std::chrono::steady_clock::now();
        const auto res = baas::BAASSystemUtil::run_process(self_exe, {"--child-spawn-sleeper"}, opts);
        const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - start
        ).count();
        REQUIRE(res.launched && res.timed_out && !res.ok() && res.exit_code == -1,
                "Grandchild holding pipe open past timeout_ms must time out with exit_code == -1");
        REQUIRE(elapsed_ms < 2500, "Grandchild pipe timeout must not hang");

        const std::string marker = "GRANDCHILD_PID=";
        const std::size_t pos = res.stdout_text.find(marker);
        REQUIRE(pos != std::string::npos, "Child must report grandchild PID before exiting");
        const std::uint64_t gp_pid = std::stoull(res.stdout_text.substr(pos + marker.size()));
        REQUIRE(gp_pid > 0 && wait_for_pid_dead(gp_pid, 2000),
                "Grandchild process must be terminated by OS Job Object / process group kill");
    }

#ifdef _WIN32
    // Verify PROC_THREAD_ATTRIBUTE_HANDLE_LIST blocks unrelated inheritable parent handles.
    {
        SECURITY_ATTRIBUTES sa{};
        sa.nLength = sizeof(sa);
        sa.bInheritHandle = TRUE;
        HANDLE canary_read = nullptr;
        HANDLE canary_write = nullptr;
        REQUIRE(CreatePipe(&canary_read, &canary_write, &sa, 0) != FALSE,
                "CreatePipe canary handle failed");
        const char kMagic[] = "BAAS_CANARY_PIPE";
        DWORD written = 0;
        REQUIRE(WriteFile(canary_write, kMagic, static_cast<DWORD>(sizeof(kMagic) - 1), &written, nullptr) != FALSE,
                "WriteFile canary sentinel failed");
        const std::string handle_arg =
                std::to_string(reinterpret_cast<std::uintptr_t>(canary_read));
        const auto res = baas::BAASSystemUtil::run_process(
                self_exe, {"--child-check-handle", handle_arg}
        );
        CloseHandle(canary_write);
        CloseHandle(canary_read);
        REQUIRE(res.ok() && res.stdout_text.find("INHERITED=0") != std::string::npos,
                "Child must not inherit unrelated inheritable parent handles");
    }
#endif
}

void test_winsock_guard_and_concurrent_handle_leak_stress(const std::filesystem::path& self_exe)
{
    // Nested, moved, and concurrent BAASWinsockGuard instances must be idempotent.
    {
        baas::BAASWinsockGuard g1;
        REQUIRE(g1.initialized(), "First BAASWinsockGuard must initialize");
        {
            baas::BAASWinsockGuard g2;
            REQUIRE(g2.initialized(), "Nested BAASWinsockGuard must initialize");
            baas::BAASWinsockGuard g3(std::move(g2));
            REQUIRE(g3.initialized() && !g2.initialized(), "Move ctor must transfer ownership");
            baas::BAASWinsockGuard g4;
            g4 = std::move(g3);
            REQUIRE(g4.initialized() && !g3.initialized(), "Move assign must transfer ownership");
        }
        REQUIRE(baas::BAASSystemUtil::initWinsock(), "initWinsock must be idempotent");
        REQUIRE(baas::BAASSystemUtil::initWinsock(), "Repeated initWinsock must remain true");
    }

    std::atomic<int> failures{0};
    std::vector<std::thread> threads;
    for (int i = 0; i < 4; ++i) {
        threads.emplace_back([&]() {
            baas::BAASWinsockGuard g;
            if (!g.initialized() || !baas::BAASSystemUtil::initWinsock()) {
                failures.fetch_add(1);
            }
        });
    }
    for (auto& t : threads) {
        t.join();
    }
    REQUIRE(failures.load() == 0, "Concurrent BAASWinsockGuard construction must succeed");

    // Warm up one run before snapshotting OS handle count, then run 8-thread x 15-iter stress.
    {
        const auto warm = baas::BAASSystemUtil::run_process(self_exe, {"--child-echo", "warmup"});
        REQUIRE(warm.ok(), "Warmup run_process must succeed");
    }

#ifdef _WIN32
    DWORD handles_before = 0;
    REQUIRE(GetProcessHandleCount(GetCurrentProcess(), &handles_before) != 0,
            "GetProcessHandleCount(before) failed");
#endif

    std::atomic<int> stress_failures{0};
    std::vector<std::thread> stress_threads;
    for (int t = 0; t < 8; ++t) {
        stress_threads.emplace_back([&, t]() {
            for (int iter = 0; iter < 15; ++iter) {
                baas::BAASProcessOptions opts;
                opts.timeout_ms = (iter % 3 == 0) ? 5000 : 0;
                opts.capture_stderr = (iter % 2 == 0);
                const std::string tag = "t" + std::to_string(t) + "_i" + std::to_string(iter);
                const auto res = baas::BAASSystemUtil::run_process(
                        self_exe, {"--child-echo", tag}, opts
                );
                if (!res.ok() || res.stdout_text.find("ARG[0]=" + tag) == std::string::npos) {
                    stress_failures.fetch_add(1);
                }
            }
        });
    }
    for (auto& th : stress_threads) {
        th.join();
    }
    REQUIRE(stress_failures.load() == 0,
            "8-thread x 15-iter concurrent run_process stress must have 0 failures");

#ifdef _WIN32
    DWORD handles_after = 0;
    REQUIRE(GetProcessHandleCount(GetCurrentProcess(), &handles_after) != 0,
            "GetProcessHandleCount(after) failed");
    REQUIRE(handles_after <= handles_before + 4,
            "Concurrent run_process stress leaked OS handles: before=" +
                    std::to_string(handles_before) + " after=" + std::to_string(handles_after));
#endif
}

} // namespace

int main(
        int argc,
        char** argv
)
{
    try {
        const auto args = collect_utf8_argv(argc, argv);
        if (args.size() >= 2 && args[1].starts_with("--child-")) {
            return run_child_mode(args);
        }

        const std::filesystem::path self_exe = current_executable_path(argc > 0 ? argv[0] : "");
        test_quote_windows_arg_rules();
        test_shell_injection_immunity_and_unicode_args(self_exe);
        test_cve_2024_24576_batch_and_embedded_nul_rejection(self_exe);
        test_exit_codes_timeout_pipes_and_isolation(self_exe);
        test_winsock_guard_and_concurrent_handle_leak_stress(self_exe);
        std::cout << "BAASSystemUtilTest PASSED all checks.\n";
        return 0;
    } catch (const std::exception& ex) {
        std::cerr << "BAASSystemUtilTest FAILED: " << ex.what() << '\n';
        return 1;
    }
}
