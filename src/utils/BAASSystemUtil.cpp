#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <WinSock2.h>
#include <windows.h>
#else
#include <cerrno>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#include "utils/BAASSystemUtil.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <thread>
#include <utility>

#include "BAASExceptions.h"
#include "utils/BAASStringUtil.h"
#include "utils/BAASTextUtil.h"

#ifndef _WIN32
extern char** environ;
#endif

BAAS_NAMESPACE_BEGIN

namespace {

bool split_legacy_command_line(
        std::string_view command,
        std::string& program_out,
        std::vector<std::string>& args_out
)
{
    program_out.clear();
    args_out.clear();

    std::vector<std::string> tokens;
    std::string current;
    bool in_quotes = false;
    bool token_started = false;

    for (std::size_t i = 0; i < command.size(); ++i) {
        const char ch = command[i];
        if (ch == '"') {
            in_quotes = !in_quotes;
            token_started = true;
            continue;
        }
        if (!in_quotes && (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n')) {
            if (token_started) {
                tokens.push_back(std::move(current));
                current.clear();
                token_started = false;
            }
            continue;
        }
        current.push_back(ch);
        token_started = true;
    }
    if (token_started) {
        tokens.push_back(std::move(current));
    }
    if (tokens.empty()) {
        return false;
    }

    program_out = std::move(tokens[0]);
    for (std::size_t i = 1; i < tokens.size(); ++i) {
        args_out.push_back(std::move(tokens[i]));
    }
    return true;
}

std::filesystem::path legacy_program_to_path(const std::string& token)
{
    std::filesystem::path parsed;
    if (BAASTextUtil::try_utf8_to_path(token, parsed)) {
        return parsed;
    }
    return std::filesystem::path(token);
}

#ifdef _WIN32

class ScopedWinHandle {
public:
    ScopedWinHandle() = default;
    explicit ScopedWinHandle(HANDLE handle) noexcept
        : handle_(handle)
    {
    }

    ~ScopedWinHandle() noexcept
    {
        reset();
    }

    ScopedWinHandle(const ScopedWinHandle&) = delete;
    ScopedWinHandle& operator=(const ScopedWinHandle&) = delete;

    ScopedWinHandle(ScopedWinHandle&& other) noexcept
        : handle_(std::exchange(other.handle_, INVALID_HANDLE_VALUE))
    {
    }

    ScopedWinHandle& operator=(ScopedWinHandle&& other) noexcept
    {
        if (this != &other) {
            reset();
            handle_ = std::exchange(other.handle_, INVALID_HANDLE_VALUE);
        }
        return *this;
    }

    void reset(HANDLE next = INVALID_HANDLE_VALUE) noexcept
    {
        if (handle_ != nullptr && handle_ != INVALID_HANDLE_VALUE) {
            CloseHandle(handle_);
        }
        handle_ = next;
    }

    [[nodiscard]] HANDLE get() const noexcept
    {
        return handle_;
    }

    [[nodiscard]] bool valid() const noexcept
    {
        return handle_ != nullptr && handle_ != INVALID_HANDLE_VALUE;
    }

private:
    HANDLE handle_ = INVALID_HANDLE_VALUE;
};

class ScopedProcThreadAttrList {
public:
    ~ScopedProcThreadAttrList() noexcept
    {
        if (initialized_ && list_ != nullptr) {
            DeleteProcThreadAttributeList(list_);
        }
    }

    bool init(std::vector<HANDLE>& handles)
    {
        SIZE_T required_size = 0;
        InitializeProcThreadAttributeList(nullptr, 1, 0, &required_size);
        if (required_size == 0) {
            return false;
        }
        storage_.resize(required_size);
        list_ = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage_.data());
        if (!InitializeProcThreadAttributeList(list_, 1, 0, &required_size)) {
            list_ = nullptr;
            return false;
        }
        initialized_ = true;
        if (!UpdateProcThreadAttribute(
                    list_,
                    0,
                    PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                    handles.data(),
                    handles.size() * sizeof(HANDLE),
                    nullptr,
                    nullptr
            )) {
            return false;
        }
        return true;
    }

    [[nodiscard]] LPPROC_THREAD_ATTRIBUTE_LIST get() const noexcept
    {
        return list_;
    }

private:
    std::vector<std::uint8_t> storage_;
    LPPROC_THREAD_ATTRIBUTE_LIST list_ = nullptr;
    bool initialized_ = false;
};

std::string format_win32_error(DWORD error_code)
{
    return "Win32 error " + std::to_string(error_code);
}

bool create_capture_pipe(
        ScopedWinHandle& read_end,
        ScopedWinHandle& write_end
)
{
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    sa.lpSecurityDescriptor = nullptr;

    HANDLE raw_read = INVALID_HANDLE_VALUE;
    HANDLE raw_write = INVALID_HANDLE_VALUE;
    if (!CreatePipe(&raw_read, &raw_write, &sa, 0)) {
        return false;
    }
    read_end.reset(raw_read);
    write_end.reset(raw_write);
    if (!SetHandleInformation(read_end.get(), HANDLE_FLAG_INHERIT, 0)) {
        read_end.reset();
        write_end.reset();
        return false;
    }
    return true;
}

void drain_win_pipe(
        HANDLE read_handle,
        std::size_t max_bytes,
        std::string& out
)
{
    std::array<char, 4096> buffer{};
    DWORD bytes_read = 0;
    while (ReadFile(read_handle, buffer.data(), static_cast<DWORD>(buffer.size()), &bytes_read, nullptr) &&
           bytes_read > 0) {
        if (out.size() < max_bytes) {
            const std::size_t remaining = max_bytes - out.size();
            const std::size_t to_copy = std::min<std::size_t>(remaining, static_cast<std::size_t>(bytes_read));
            out.append(buffer.data(), to_copy);
        }
    }
}

void add_unique_handle(
        std::vector<HANDLE>& handles,
        HANDLE h
)
{
    if (h == nullptr || h == INVALID_HANDLE_VALUE) {
        return;
    }
    if (std::find(handles.begin(), handles.end(), h) == handles.end()) {
        handles.push_back(h);
    }
}

#else

class ScopedFd {
public:
    ScopedFd() = default;
    explicit ScopedFd(int fd) noexcept
        : fd_(fd)
    {
    }

    ~ScopedFd() noexcept
    {
        reset();
    }

    ScopedFd(const ScopedFd&) = delete;
    ScopedFd& operator=(const ScopedFd&) = delete;

    void reset(int next = -1) noexcept
    {
        if (fd_ >= 0) {
            ::close(fd_);
        }
        fd_ = next;
    }

    [[nodiscard]] int get() const noexcept
    {
        return fd_;
    }

    [[nodiscard]] bool valid() const noexcept
    {
        return fd_ >= 0;
    }

private:
    int fd_ = -1;
};

bool create_cloexec_pipe(
        ScopedFd& read_end,
        ScopedFd& write_end
)
{
    int fds[2] = {-1, -1};
    if (::pipe(fds) != 0) {
        return false;
    }
    read_end.reset(fds[0]);
    write_end.reset(fds[1]);
    if (::fcntl(read_end.get(), F_SETFD, FD_CLOEXEC) != 0 ||
        ::fcntl(write_end.get(), F_SETFD, FD_CLOEXEC) != 0) {
        read_end.reset();
        write_end.reset();
        return false;
    }
    return true;
}

void set_nonblocking(int fd) noexcept
{
    const int flags = ::fcntl(fd, F_GETFL, 0);
    if (flags >= 0) {
        (void)::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    }
}

#endif

} // namespace

BAASWinsockGuard::BAASWinsockGuard() noexcept
{
#ifdef _WIN32
    WSADATA wsa_data{};
    active_ = (WSAStartup(MAKEWORD(2, 2), &wsa_data) == 0);
#else
    active_ = true;
#endif
}

BAASWinsockGuard::~BAASWinsockGuard() noexcept
{
#ifdef _WIN32
    if (active_) {
        WSACleanup();
    }
#endif
    active_ = false;
}

BAASWinsockGuard::BAASWinsockGuard(BAASWinsockGuard&& other) noexcept
    : active_(std::exchange(other.active_, false))
{
}

BAASWinsockGuard& BAASWinsockGuard::operator=(BAASWinsockGuard&& other) noexcept
{
    if (this != &other) {
#ifdef _WIN32
        if (active_) {
            WSACleanup();
        }
#endif
        active_ = std::exchange(other.active_, false);
    }
    return *this;
}

bool BAASSystemUtil::initWinsock()
{
    static const BAASWinsockGuard kProcessWinsockGuard;
    return kProcessWinsockGuard.initialized();
}

std::wstring BAASSystemUtil::quote_windows_arg(std::wstring_view arg)
{
    if (!arg.empty() && arg.find_first_of(L" \t\n\v\"") == std::wstring_view::npos) {
        return std::wstring(arg);
    }

    std::wstring quoted;
    quoted.reserve(arg.size() + 2);
    quoted.push_back(L'"');

    for (auto it = arg.begin();; ++it) {
        std::size_t backslashes = 0;
        while (it != arg.end() && *it == L'\\') {
            ++it;
            ++backslashes;
        }
        if (it == arg.end()) {
            quoted.append(backslashes * 2, L'\\');
            break;
        }
        if (*it == L'"') {
            quoted.append(backslashes * 2 + 1, L'\\');
            quoted.push_back(L'"');
        } else {
            quoted.append(backslashes, L'\\');
            quoted.push_back(*it);
        }
    }

    quoted.push_back(L'"');
    return quoted;
}

BAASProcessResult BAASSystemUtil::run_process(
        const std::filesystem::path& executable,
        const std::vector<std::string>& args,
        const BAASProcessOptions& options
)
{
    BAASProcessResult result;
    if (executable.empty()) {
        result.error_message = "Executable path is empty";
        return result;
    }

#ifdef _WIN32
    const std::wstring exe_wide = executable.wstring();
    std::wstring cmdline = quote_windows_arg(exe_wide);
    for (const std::string& arg : args) {
        std::wstring wide_arg;
        if (!BAASStringUtil::str2wstr(arg, wide_arg)) {
            result.error_message = "Invalid UTF-8 in process argument";
            return result;
        }
        cmdline.push_back(L' ');
        cmdline.append(quote_windows_arg(wide_arg));
    }

    ScopedWinHandle stdout_read;
    ScopedWinHandle stdout_write;
    ScopedWinHandle stderr_read;
    ScopedWinHandle stderr_write;
    ScopedWinHandle nul_in;
    ScopedWinHandle nul_out;

    const bool use_std_handles = options.capture_stdout || options.capture_stderr;
    if (options.capture_stdout && !create_capture_pipe(stdout_read, stdout_write)) {
        result.error_message = "Failed to create stdout pipe: " + format_win32_error(GetLastError());
        return result;
    }
    if (options.capture_stderr && !create_capture_pipe(stderr_read, stderr_write)) {
        result.error_message = "Failed to create stderr pipe: " + format_win32_error(GetLastError());
        return result;
    }

    std::vector<HANDLE> inherited_handles;
    STARTUPINFOEXW startup_ex{};
    startup_ex.StartupInfo.cb = sizeof(STARTUPINFOW);
    DWORD creation_flags = CREATE_NO_WINDOW;
    BOOL inherit_flag = options.inherit_handles ? TRUE : FALSE;
    ScopedProcThreadAttrList attr_list;

    if (use_std_handles) {
        SECURITY_ATTRIBUTES sa{};
        sa.nLength = sizeof(sa);
        sa.bInheritHandle = TRUE;

        nul_in.reset(CreateFileW(
                L"NUL",
                GENERIC_READ,
                FILE_SHARE_READ | FILE_SHARE_WRITE,
                &sa,
                OPEN_EXISTING,
                FILE_ATTRIBUTE_NORMAL,
                nullptr
        ));
        if (!options.capture_stdout || !options.capture_stderr) {
            nul_out.reset(CreateFileW(
                    L"NUL",
                    GENERIC_WRITE,
                    FILE_SHARE_READ | FILE_SHARE_WRITE,
                    &sa,
                    OPEN_EXISTING,
                    FILE_ATTRIBUTE_NORMAL,
                    nullptr
            ));
        }

        startup_ex.StartupInfo.dwFlags |= STARTF_USESTDHANDLES;
        startup_ex.StartupInfo.hStdInput = nul_in.valid() ? nul_in.get() : INVALID_HANDLE_VALUE;
        startup_ex.StartupInfo.hStdOutput =
                options.capture_stdout ? stdout_write.get()
                                       : (nul_out.valid() ? nul_out.get() : INVALID_HANDLE_VALUE);
        startup_ex.StartupInfo.hStdError =
                options.capture_stderr ? stderr_write.get()
                                       : (nul_out.valid() ? nul_out.get() : INVALID_HANDLE_VALUE);

        add_unique_handle(inherited_handles, startup_ex.StartupInfo.hStdInput);
        add_unique_handle(inherited_handles, startup_ex.StartupInfo.hStdOutput);
        add_unique_handle(inherited_handles, startup_ex.StartupInfo.hStdError);

        if (!options.inherit_handles && !inherited_handles.empty() && attr_list.init(inherited_handles)) {
            startup_ex.StartupInfo.cb = sizeof(STARTUPINFOEXW);
            startup_ex.lpAttributeList = attr_list.get();
            creation_flags |= EXTENDED_STARTUPINFO_PRESENT;
        }
        inherit_flag = TRUE;
    }

    const wchar_t* app_name = executable.has_parent_path() ? exe_wide.c_str() : nullptr;
    const std::wstring cwd_wide = options.working_directory.empty()
                                          ? std::wstring{}
                                          : options.working_directory.wstring();
    const wchar_t* cwd_ptr = cwd_wide.empty() ? nullptr : cwd_wide.c_str();

    std::vector<wchar_t> mutable_cmdline(cmdline.begin(), cmdline.end());
    mutable_cmdline.push_back(L'\0');

    PROCESS_INFORMATION pi{};
    const BOOL created = CreateProcessW(
            app_name,
            mutable_cmdline.data(),
            nullptr,
            nullptr,
            inherit_flag,
            creation_flags,
            nullptr,
            cwd_ptr,
            &startup_ex.StartupInfo,
            &pi
    );

    // Close parent-side child handle copies immediately so pipe EOF propagates cleanly.
    stdout_write.reset();
    stderr_write.reset();
    nul_in.reset();
    nul_out.reset();

    if (!created) {
        result.error_message = "CreateProcessW failed: " + format_win32_error(GetLastError());
        return result;
    }

    ScopedWinHandle proc_handle(pi.hProcess);
    ScopedWinHandle thread_handle(pi.hThread);
    result.launched = true;

    std::thread stdout_reader;
    std::thread stderr_reader;
    if (options.capture_stdout && stdout_read.valid()) {
        stdout_reader = std::thread(
                drain_win_pipe,
                stdout_read.get(),
                options.max_output_bytes,
                std::ref(result.stdout_text)
        );
    }
    if (options.capture_stderr && stderr_read.valid()) {
        stderr_reader = std::thread(
                drain_win_pipe,
                stderr_read.get(),
                options.max_output_bytes,
                std::ref(result.stderr_text)
        );
    }

    const DWORD wait_ms = options.timeout_ms == 0 ? INFINITE : static_cast<DWORD>(options.timeout_ms);
    const DWORD wait_rc = WaitForSingleObject(proc_handle.get(), wait_ms);
    if (wait_rc == WAIT_TIMEOUT) {
        result.timed_out = true;
        result.error_message = "Process timed out after " + std::to_string(options.timeout_ms) + " ms";
        TerminateProcess(proc_handle.get(), 1);
        WaitForSingleObject(proc_handle.get(), 5000);
    } else if (wait_rc != WAIT_OBJECT_0) {
        result.error_message = "WaitForSingleObject failed: " + format_win32_error(GetLastError());
    }

    if (stdout_reader.joinable()) {
        stdout_reader.join();
    }
    if (stderr_reader.joinable()) {
        stderr_reader.join();
    }

    DWORD exit_code = 0;
    if (GetExitCodeProcess(proc_handle.get(), &exit_code)) {
        result.exit_code = static_cast<int>(exit_code);
    }
    return result;
#else
    ScopedFd stdout_read;
    ScopedFd stdout_write;
    ScopedFd stderr_read;
    ScopedFd stderr_write;

    if (options.capture_stdout && !create_cloexec_pipe(stdout_read, stdout_write)) {
        result.error_message = "Failed to create stdout pipe";
        return result;
    }
    if (options.capture_stderr && !create_cloexec_pipe(stderr_read, stderr_write)) {
        result.error_message = "Failed to create stderr pipe";
        return result;
    }

    posix_spawn_file_actions_t actions{};
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
#if defined(__APPLE__) || (defined(__GLIBC__) && (__GLIBC__ > 2 || (__GLIBC__ == 2 && __GLIBC_MINOR__ >= 29)))
    if (!options.working_directory.empty()) {
        posix_spawn_file_actions_addchdir_np(&actions, options.working_directory.c_str());
    }
#endif
    if (options.capture_stdout) {
        posix_spawn_file_actions_adddup2(&actions, stdout_write.get(), STDOUT_FILENO);
    } else {
        posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, "/dev/null", O_WRONLY, 0);
    }
    if (options.capture_stderr) {
        posix_spawn_file_actions_adddup2(&actions, stderr_write.get(), STDERR_FILENO);
    } else {
        posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
    }

    const std::string exe_utf8 = executable.native();
    std::vector<std::string> argv_storage;
    argv_storage.reserve(args.size() + 1);
    argv_storage.push_back(exe_utf8);
    for (const std::string& arg : args) {
        argv_storage.push_back(arg);
    }
    std::vector<char*> argv_ptrs;
    argv_ptrs.reserve(argv_storage.size() + 1);
    for (std::string& item : argv_storage) {
        argv_ptrs.push_back(item.data());
    }
    argv_ptrs.push_back(nullptr);

    pid_t pid = -1;
    const bool has_slash = exe_utf8.find('/') != std::string::npos;
    const int spawn_rc = has_slash
                                 ? ::posix_spawn(&pid, exe_utf8.c_str(), &actions, nullptr, argv_ptrs.data(), environ)
                                 : ::posix_spawnp(&pid, exe_utf8.c_str(), &actions, nullptr, argv_ptrs.data(), environ);
    posix_spawn_file_actions_destroy(&actions);

    stdout_write.reset();
    stderr_write.reset();

    if (spawn_rc != 0) {
        result.error_message = std::string("posix_spawn failed: ") + std::strerror(spawn_rc);
        return result;
    }

    result.launched = true;
    if (stdout_read.valid()) {
        set_nonblocking(stdout_read.get());
    }
    if (stderr_read.valid()) {
        set_nonblocking(stderr_read.get());
    }

    const auto start_time = std::chrono::steady_clock::now();
    bool child_exited = false;
    int status = 0;

    auto read_available = [&](ScopedFd& fd, std::string& out) {
        std::array<char, 4096> buf{};
        for (;;) {
            const ssize_t n = ::read(fd.get(), buf.data(), buf.size());
            if (n > 0) {
                if (out.size() < options.max_output_bytes) {
                    const std::size_t rem = options.max_output_bytes - out.size();
                    out.append(buf.data(), std::min<std::size_t>(rem, static_cast<std::size_t>(n)));
                }
            } else if (n == 0) {
                fd.reset();
                break;
            } else {
                if (errno == EAGAIN || errno == EWOULDBLOCK) {
                    break;
                }
                if (errno == EINTR) {
                    continue;
                }
                fd.reset();
                break;
            }
        }
    };

    while (!child_exited || stdout_read.valid() || stderr_read.valid()) {
        if (!child_exited && options.timeout_ms > 0) {
            const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - start_time
            ).count();
            if (elapsed >= static_cast<long long>(options.timeout_ms)) {
                result.timed_out = true;
                result.error_message =
                        "Process timed out after " + std::to_string(options.timeout_ms) + " ms";
                ::kill(pid, SIGKILL);
                (void)::waitpid(pid, &status, 0);
                child_exited = true;
                break;
            }
        }

        std::array<pollfd, 2> pfds{};
        nfds_t nfds = 0;
        int stdout_idx = -1;
        int stderr_idx = -1;
        if (stdout_read.valid()) {
            stdout_idx = static_cast<int>(nfds);
            pfds[nfds++] = pollfd{stdout_read.get(), POLLIN, 0};
        }
        if (stderr_read.valid()) {
            stderr_idx = static_cast<int>(nfds);
            pfds[nfds++] = pollfd{stderr_read.get(), POLLIN, 0};
        }

        if (nfds > 0) {
            const int poll_rc = ::poll(pfds.data(), nfds, 20);
            if (poll_rc > 0) {
                if (stdout_idx >= 0 && (pfds[stdout_idx].revents & (POLLIN | POLLHUP | POLLERR))) {
                    read_available(stdout_read, result.stdout_text);
                }
                if (stderr_idx >= 0 && (pfds[stderr_idx].revents & (POLLIN | POLLHUP | POLLERR))) {
                    read_available(stderr_read, result.stderr_text);
                }
            }
        } else if (!child_exited) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }

        if (!child_exited) {
            const pid_t w = ::waitpid(pid, &status, WNOHANG);
            if (w == pid) {
                child_exited = true;
            }
        }
    }

    if (!result.timed_out) {
        if (WIFEXITED(status)) {
            result.exit_code = WEXITSTATUS(status);
        } else if (WIFSIGNALED(status)) {
            result.exit_code = 128 + WTERMSIG(status);
        }
    }
    return result;
#endif
}

void BAASSystemUtil::executeCommandWithoutOutPut(const std::string& command)
{
    std::string program;
    std::vector<std::string> args;
    if (!split_legacy_command_line(command, program, args)) {
        throw RuntimeError("Failed to execute empty command");
    }
    BAASProcessOptions options;
    options.capture_stdout = false;
    options.capture_stderr = false;
    const BAASProcessResult res = run_process(legacy_program_to_path(program), args, options);
    if (!res.ok()) {
        throw RuntimeError("Failed to execute command : " + command);
    }
}

std::string BAASSystemUtil::executeCommandAndGetOutput(const std::string& command)
{
    std::string program;
    std::vector<std::string> args;
    if (!split_legacy_command_line(command, program, args)) {
        throw RuntimeError("Failed to execute empty command");
    }
    BAASProcessOptions options;
    options.capture_stdout = true;
    options.capture_stderr = false;
    const BAASProcessResult res = run_process(legacy_program_to_path(program), args, options);
    if (!res.launched) {
        throw RuntimeError("Failed to execute command : " + res.error_message);
    }
    return res.stdout_text;
}

BAAS_NAMESPACE_END
