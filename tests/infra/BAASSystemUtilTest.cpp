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
#include <unistd.h>
#endif

#include <atomic>
#include <chrono>
#include <filesystem>
#include <iostream>
#include <random>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "BAASExceptions.h"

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
        const std::size_t n = args.size() >= 3 ? static_cast<std::size_t>(std::stoull(args[2])) : 65536;
        const std::string chunk_out(4096, 'O');
        const std::string chunk_err(4096, 'E');
        std::size_t written = 0;
        while (written < n) {
            const std::size_t step = std::min<std::size_t>(4096, n - written);
            std::cout.write(chunk_out.data(), static_cast<std::streamsize>(step));
            std::cerr.write(chunk_err.data(), static_cast<std::streamsize>(step));
            written += step;
        }
        std::cout.flush();
        std::cerr.flush();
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
        // Spawn a grandchild inheriting our stdout/stderr pipes, then exit immediately.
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
        return gp > 0 ? 0 : 12;
#endif
    }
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

void test_exit_codes_timeout_large_output_and_cwd(const std::filesystem::path& self_exe)
{
    // Non-zero exit code.
    {
        const auto res = baas::BAASSystemUtil::run_process(self_exe, {"--child-exit", "42"});
        REQUIRE(res.launched && !res.timed_out && !res.ok() && res.exit_code == 42,
                "Must capture exact non-zero exit code 42");
    }

    // Timeout kills child cleanly without hanging.
    {
        baas::BAASProcessOptions opts;
        opts.timeout_ms = 150;
        const auto start = std::chrono::steady_clock::now();
        const auto res = baas::BAASSystemUtil::run_process(self_exe, {"--child-sleep", "5000"}, opts);
        const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - start
        ).count();
        REQUIRE(res.launched && res.timed_out && !res.ok(),
                "Sleeping child must time out cleanly");
        REQUIRE(elapsed_ms < 2500, "Timeout must terminate child promptly");
    }

    // Simultaneous 64 KiB stdout + 64 KiB stderr must never deadlock.
    {
        const auto res = baas::BAASSystemUtil::run_process(self_exe, {"--child-large", "65536"});
        REQUIRE(res.ok(), "Large concurrent stdout/stderr capture must succeed");
        REQUIRE(res.stdout_text.size() == 65536 && res.stderr_text.size() == 65536,
                "Both stdout and stderr must capture exact 65536 bytes");
    }

    // Bounded max_output_bytes still drains excess bytes without deadlocking.
    {
        baas::BAASProcessOptions opts;
        opts.max_output_bytes = 1024;
        const auto res = baas::BAASSystemUtil::run_process(self_exe, {"--child-large", "32768"}, opts);
        REQUIRE(res.ok() && res.stdout_text.size() == 1024 && res.stderr_text.size() == 1024,
                "max_output_bytes must cap captured output while draining pipe");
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

    // Uncaptured child (capture_stdout=false, capture_stderr=false) must leak 0 bytes to parent streams.
    {
        const auto res = baas::BAASSystemUtil::run_process(self_exe, {"--child-run-uncaptured"});
        REQUIRE(res.ok(), "Uncaptured wrapper child must exit 0");
        REQUIRE(res.stdout_text.empty() && res.stderr_text.empty(),
                "Uncaptured child must redirect stdout/stderr to NUL and leak 0 bytes to parent");
    }

    // Grandchild holding pipe write ends open after direct child exits must respect timeout_ms.
    {
        baas::BAASProcessOptions opts;
        opts.timeout_ms = 250;
        const auto start = std::chrono::steady_clock::now();
        const auto res = baas::BAASSystemUtil::run_process(self_exe, {"--child-spawn-sleeper"}, opts);
        const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - start
        ).count();
        REQUIRE(res.launched && res.timed_out && !res.ok(),
                "Grandchild holding pipe open past timeout_ms must trigger clean timeout");
        REQUIRE(elapsed_ms < 2500, "Grandchild pipe timeout must not hang");
    }
}

void test_winsock_guard_and_legacy_wrappers(const std::filesystem::path& self_exe)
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

    // Legacy string-command wrappers routed via run_process.
    const std::string cmd_ok = "\"" + baas::BAASTextUtil::path_to_utf8(self_exe) + "\" --child-echo hello";
    const std::string out = baas::BAASSystemUtil::executeCommandAndGetOutput(cmd_ok);
    REQUIRE(out.find("ARG[0]=hello") != std::string::npos,
            "Legacy executeCommandAndGetOutput must capture stdout safely");

    baas::BAASSystemUtil::executeCommandWithoutOutPut(
            "\"" + baas::BAASTextUtil::path_to_utf8(self_exe) + "\" --child-exit 0"
    );

    bool threw_on_fail = false;
    try {
        baas::BAASSystemUtil::executeCommandWithoutOutPut(
                "\"" + baas::BAASTextUtil::path_to_utf8(self_exe) + "\" --child-exit 7"
        );
    } catch (const baas::RuntimeError&) {
        threw_on_fail = true;
    }
    REQUIRE(threw_on_fail, "Legacy executeCommandWithoutOutPut must throw RuntimeError on non-zero exit");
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
        test_exit_codes_timeout_large_output_and_cwd(self_exe);
        test_winsock_guard_and_legacy_wrappers(self_exe);
        std::cout << "BAASSystemUtilTest PASSED all checks.\n";
        return 0;
    } catch (const std::exception& ex) {
        std::cerr << "BAASSystemUtilTest FAILED: " << ex.what() << '\n';
        return 1;
    }
}
