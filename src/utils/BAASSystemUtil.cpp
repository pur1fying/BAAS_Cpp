#include "utils/BAASSystemUtil.h"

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
#include <fcntl.h>
#include <poll.h>
#include <sys/wait.h>
#include <unistd.h>
#if !defined(__ANDROID__) || (defined(__ANDROID_API__) && __ANDROID_API__ >= 28)
#define BAAS_HAS_POSIX_SPAWN 1
#include <spawn.h>
#else
#define BAAS_HAS_POSIX_SPAWN 0
#endif
#if BAAS_HAS_POSIX_SPAWN &&                                                                        \
        (defined(__APPLE__) ||                                                                     \
         (defined(__GLIBC__) && (__GLIBC__ > 2 || (__GLIBC__ == 2 && __GLIBC_MINOR__ >= 29))) ||   \
         (defined(__ANDROID_API__) && __ANDROID_API__ >= 34))
#define BAAS_HAS_POSIX_SPAWN_CHDIR 1
#else
#define BAAS_HAS_POSIX_SPAWN_CHDIR 0
#endif
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <limits>
#include <mutex>
#include <system_error>
#include <thread>
#include <utility>

#include "utils/BAASStringUtil.h"

#ifndef _WIN32
extern char** environ;
#endif

BAAS_NAMESPACE_BEGIN

namespace {

constexpr std::size_t kPipeBufferBytes = 65536;

void append_quoted_windows_arg(
        std::wstring_view arg,
        std::wstring& out
)
{
    if (!arg.empty() && arg.find_first_of(L" \t\n\v\"") == std::wstring_view::npos) {
        out.append(arg);
        return;
    }

    out.reserve(out.size() + arg.size() + 2);
    out.push_back(L'"');

    for (auto it = arg.begin();; ++it) {
        std::size_t backslashes = 0;
        while (it != arg.end() && *it == L'\\') {
            ++it;
            ++backslashes;
        }
        if (it == arg.end()) {
            out.append(backslashes * 2, L'\\');
            break;
        }
        if (*it == L'"') {
            out.append(backslashes * 2 + 1, L'\\');
            out.push_back(L'"');
        } else {
            out.append(backslashes, L'\\');
            out.push_back(*it);
        }
    }

    out.push_back(L'"');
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
        if (handles.empty()) {
            return false;
        }
        SIZE_T required_size = 0;
        InitializeProcThreadAttributeList(nullptr, 1, 0, &required_size);
        if (required_size == 0) {
            return false;
        }
        if (required_size <= inline_storage_.size()) {
            list_ = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(inline_storage_.data());
        } else {
            heap_storage_.resize(required_size);
            list_ = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(heap_storage_.data());
        }
        if (!InitializeProcThreadAttributeList(list_, 1, 0, &required_size)) {
            list_ = nullptr;
            return false;
        }
        initialized_ = true;
        return UpdateProcThreadAttribute(
                       list_,
                       0,
                       PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                       handles.data(),
                       handles.size() * sizeof(HANDLE),
                       nullptr,
                       nullptr
               ) != 0;
    }

    [[nodiscard]] LPPROC_THREAD_ATTRIBUTE_LIST get() const noexcept
    {
        return list_;
    }

private:
    alignas(void*) std::array<std::byte, 128> inline_storage_{};
    std::vector<std::uint8_t> heap_storage_;
    LPPROC_THREAD_ATTRIBUTE_LIST list_ = nullptr;
    bool initialized_ = false;
};

class ScopedWinChildGuard {
public:
    ScopedWinChildGuard(
            HANDLE proc_handle,
            HANDLE job_handle
    ) noexcept
        : proc_handle_(proc_handle),
          job_handle_(job_handle)
    {
    }

    ~ScopedWinChildGuard() noexcept
    {
        if (!armed_) {
            return;
        }
        if (job_handle_ != nullptr && job_handle_ != INVALID_HANDLE_VALUE) {
            TerminateJobObject(job_handle_, 1);
        }
        if (proc_handle_ != nullptr && proc_handle_ != INVALID_HANDLE_VALUE) {
            TerminateProcess(proc_handle_, 1);
            WaitForSingleObject(proc_handle_, 2000);
        }
    }

    ScopedWinChildGuard(const ScopedWinChildGuard&) = delete;
    ScopedWinChildGuard& operator=(const ScopedWinChildGuard&) = delete;

    void disarm() noexcept
    {
        armed_ = false;
    }

private:
    HANDLE proc_handle_ = INVALID_HANDLE_VALUE;
    HANDLE job_handle_ = INVALID_HANDLE_VALUE;
    bool armed_ = true;
};

std::string format_win32_error(DWORD error_code)
{
    return "Win32 error " + std::to_string(error_code);
}

bool has_windows_batch_extension(std::wstring_view segment) noexcept
{
    // Trim trailing spaces and dots ignored by Win32 path resolution.
    while (!segment.empty() && (segment.back() == L' ' || segment.back() == L'.')) {
        segment.remove_suffix(1);
    }

    const std::size_t dot = segment.rfind(L'.');
    if (dot == std::wstring_view::npos) {
        return false;
    }
    const std::wstring_view ext = segment.substr(dot);
    if (ext.size() != 4) {
        return false;
    }

    auto ascii_lower = [](wchar_t ch) noexcept -> wchar_t {
        return (ch >= L'A' && ch <= L'Z') ? static_cast<wchar_t>(ch + (L'a' - L'A')) : ch;
    };
    const wchar_t c1 = ascii_lower(ext[1]);
    const wchar_t c2 = ascii_lower(ext[2]);
    const wchar_t c3 = ascii_lower(ext[3]);
    return (c1 == L'b' && c2 == L'a' && c3 == L't') ||
           (c1 == L'c' && c2 == L'm' && c3 == L'd');
}

// Reject Windows batch scripts (.bat / .cmd) whose CreateProcessW invocation implicitly
// spawns cmd.exe /c (CVE-2024-24576 "BatBadBut"), including drive-relative paths and
// NTFS alternate data streams (e.g. "C:evil.bat", "foo.bat::$DATA", "foo:bar.bat").
bool is_windows_batch_path(std::wstring_view path_sv) noexcept
{
    const std::size_t slash = path_sv.find_last_of(L"\\/");
    std::wstring_view filename =
            (slash == std::wstring_view::npos) ? path_sv : path_sv.substr(slash + 1);

    // Strip Win32 drive-relative prefix (e.g. "C:evil.bat") before inspecting NTFS ADS ':'.
    if (slash == std::wstring_view::npos && filename.size() >= 2 && filename[1] == L':' &&
        ((filename[0] >= L'A' && filename[0] <= L'Z') ||
         (filename[0] >= L'a' && filename[0] <= L'z'))) {
        filename.remove_prefix(2);
    }

    if (has_windows_batch_extension(filename)) {
        return true;
    }

    // Check every ':'-delimited NTFS ADS segment so neither "foo.bat::$DATA" nor
    // "foo:bar.bat" / "foo:bar.cmd" / "foo:bar.bat:$DATA" can bypass the filter.
    std::size_t start = 0;
    while (start <= filename.size()) {
        const std::size_t colon = filename.find(L':', start);
        const std::wstring_view seg =
                (colon == std::wstring_view::npos)
                        ? filename.substr(start)
                        : filename.substr(start, colon - start);
        if (has_windows_batch_extension(seg)) {
            return true;
        }
        if (colon == std::wstring_view::npos) {
            break;
        }
        start = colon + 1;
    }
    return false;
}

bool search_path_win(
        const wchar_t* file_name,
        const wchar_t* extension,
        std::wstring& resolved_out
)
{
    std::array<wchar_t, MAX_PATH> stack_buf{};
    DWORD n = SearchPathW(
            nullptr,
            file_name,
            extension,
            static_cast<DWORD>(stack_buf.size()),
            stack_buf.data(),
            nullptr
    );
    if (n > 0 && n < stack_buf.size()) {
        resolved_out.assign(stack_buf.data(), n);
        return true;
    }
    if (n >= stack_buf.size()) {
        std::vector<wchar_t> heap_buf(static_cast<std::size_t>(n) + 1);
        n = SearchPathW(
                nullptr,
                file_name,
                extension,
                static_cast<DWORD>(heap_buf.size()),
                heap_buf.data(),
                nullptr
        );
        if (n > 0 && n < heap_buf.size()) {
            resolved_out.assign(heap_buf.data(), n);
            return true;
        }
    }
    return false;
}

bool resolve_windows_executable(
        const std::filesystem::path& executable,
        std::wstring& resolved_out,
        std::string& error_out
)
{
    const std::wstring& exe_wide = executable.native();
    if (is_windows_batch_path(exe_wide)) {
        error_out = "Refusing to execute Windows batch script (.bat/.cmd) in shell-free run_process";
        return false;
    }

    if (executable.has_parent_path()) {
        resolved_out = exe_wide;
        return true;
    }

    // Bare executable name: resolve explicitly via SearchPathW so CreateProcessW always receives
    // a verified concrete lpApplicationName and can never implicitly launch cmd.exe for .bat/.cmd.
    const bool has_dot = (exe_wide.find(L'.') != std::wstring::npos);
    if (has_dot) {
        if (!search_path_win(exe_wide.c_str(), nullptr, resolved_out)) {
            // SearchPathW ignores lpExtension when lpFileName already contains '.', so retry
            // explicitly with ".exe" for dotted native binaries (e.g. "my.tool" -> "my.tool.exe").
            const std::wstring with_exe = exe_wide + L".exe";
            if (!search_path_win(with_exe.c_str(), nullptr, resolved_out)) {
                std::wstring batch_probe;
                if (search_path_win((exe_wide + L".bat").c_str(), nullptr, batch_probe) ||
                    search_path_win((exe_wide + L".cmd").c_str(), nullptr, batch_probe)) {
                    error_out = "Refusing to execute Windows batch script (.bat/.cmd) in shell-free run_process";
                    return false;
                }
                error_out = "Executable not found on PATH";
                return false;
            }
        }
        if (is_windows_batch_path(resolved_out)) {
            error_out = "Refusing to execute Windows batch script (.bat/.cmd) in shell-free run_process";
            return false;
        }
        return true;
    }

    if (search_path_win(exe_wide.c_str(), L".exe", resolved_out)) {
        if (is_windows_batch_path(resolved_out)) {
            error_out = "Refusing to execute Windows batch script (.bat/.cmd) in shell-free run_process";
            return false;
        }
        return true;
    }

    std::wstring batch_probe;
    if (search_path_win(exe_wide.c_str(), L".bat", batch_probe) ||
        search_path_win(exe_wide.c_str(), L".cmd", batch_probe)) {
        error_out = "Refusing to execute Windows batch script (.bat/.cmd) in shell-free run_process";
        return false;
    }

    if (search_path_win(exe_wide.c_str(), L".com", resolved_out)) {
        return true;
    }

    error_out = "Executable not found on PATH";
    return false;
}

bool create_capture_pipe(
        ScopedWinHandle& read_end,
        ScopedWinHandle& write_end
)
{
    // Create both pipe ends non-inheritable so read_end can never leak into a concurrent child.
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = FALSE;
    sa.lpSecurityDescriptor = nullptr;

    HANDLE raw_read = INVALID_HANDLE_VALUE;
    HANDLE raw_write = INVALID_HANDLE_VALUE;
    if (!CreatePipe(&raw_read, &raw_write, &sa, static_cast<DWORD>(kPipeBufferBytes))) {
        return false;
    }
    read_end.reset(raw_read);
    write_end.reset(raw_write);
    return true;
}

bool open_nul_handle(
        DWORD desired_access,
        ScopedWinHandle& out
)
{
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = FALSE;
    sa.lpSecurityDescriptor = nullptr;

    HANDLE raw = CreateFileW(
            L"NUL",
            desired_access,
            FILE_SHARE_READ | FILE_SHARE_WRITE,
            &sa,
            OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL,
            nullptr
    );
    if (raw == INVALID_HANDLE_VALUE) {
        return false;
    }
    out.reset(raw);
    return true;
}

bool mark_handle_inheritable(HANDLE h) noexcept
{
    return h != nullptr && h != INVALID_HANDLE_VALUE &&
           SetHandleInformation(h, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT) != 0;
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

void read_pipe_to_string(
        HANDLE read_handle,
        std::size_t max_bytes,
        std::string& out,
        const std::atomic<bool>* cancel
) noexcept
{
    std::array<char, kPipeBufferBytes> buffer;
    DWORD bytes_read = 0;
    bool oom = false;

    while (cancel == nullptr || !cancel->load(std::memory_order_acquire)) {
        const BOOL ok = ReadFile(
                read_handle,
                buffer.data(),
                static_cast<DWORD>(buffer.size()),
                &bytes_read,
                nullptr
        );
        if (!ok || bytes_read == 0) {
            break;
        }
        if (!oom && out.size() < max_bytes) {
            const std::size_t rem = max_bytes - out.size();
            const std::size_t take = (std::min)(rem, static_cast<std::size_t>(bytes_read));
            try {
                out.append(buffer.data(), take);
            } catch (...) {
                // Stop storing on OOM, but continue draining the pipe so the child never deadlocks.
                oom = true;
            }
        }
    }
}

class ScopedPipeReaders {
public:
    ScopedPipeReaders() = default;

    ~ScopedPipeReaders() noexcept
    {
        cancel_and_join();
    }

    ScopedPipeReaders(const ScopedPipeReaders&) = delete;
    ScopedPipeReaders& operator=(const ScopedPipeReaders&) = delete;

    void start_reader(
            HANDLE read_handle,
            std::size_t max_bytes,
            std::string& out
    )
    {
        if (read_handle == nullptr || read_handle == INVALID_HANDLE_VALUE) {
            return;
        }
        handles_.push_back(read_handle);
        {
            std::lock_guard<std::mutex> lock(mutex_);
            ++active_readers_;
        }
        try {
            threads_.emplace_back([this, read_handle, max_bytes, &out]() noexcept {
                read_pipe_to_string(read_handle, max_bytes, out, &cancel_);
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    --active_readers_;
                }
                cv_.notify_all();
            });
        } catch (...) {
            handles_.pop_back();
            {
                std::lock_guard<std::mutex> lock(mutex_);
                --active_readers_;
            }
            cv_.notify_all();
            throw;
        }
    }

    bool wait_until(std::chrono::steady_clock::time_point deadline) noexcept
    {
        std::unique_lock<std::mutex> lock(mutex_);
        return cv_.wait_until(lock, deadline, [&]() { return active_readers_ == 0; });
    }

    void join_all() noexcept
    {
        for (std::thread& t : threads_) {
            if (t.joinable()) {
                t.join();
            }
        }
        threads_.clear();
        handles_.clear();
    }

    void cancel_and_join() noexcept
    {
        if (threads_.empty()) {
            handles_.clear();
            return;
        }
        cancel_.store(true, std::memory_order_release);
        for (;;) {
            for (HANDLE h : handles_) {
                (void)CancelIoEx(h, nullptr);
            }
            std::unique_lock<std::mutex> lock(mutex_);
            if (cv_.wait_for(lock, std::chrono::milliseconds(10), [&]() {
                    return active_readers_ == 0;
                })) {
                break;
            }
        }
        join_all();
    }

private:
    std::atomic<bool> cancel_{false};
    std::mutex mutex_;
    std::condition_variable cv_;
    int active_readers_ = 0;
    std::vector<HANDLE> handles_;
    std::vector<std::thread> threads_;
};

BAASProcessResult run_process_windows(
        const std::filesystem::path& executable,
        const std::vector<std::string>& args,
        const BAASProcessOptions& options
)
{
    BAASProcessResult result;

    std::wstring resolved_exe;
    if (!resolve_windows_executable(executable, resolved_exe, result.error_message)) {
        return result;
    }

    std::wstring cmdline;
    append_quoted_windows_arg(resolved_exe, cmdline);
    std::wstring wide_arg;
    for (const std::string& arg : args) {
        if (!BAASStringUtil::str2wstr(arg, wide_arg)) {
            result.error_message = "Invalid UTF-8 in process argument";
            return result;
        }
        cmdline.push_back(L' ');
        append_quoted_windows_arg(wide_arg, cmdline);
    }

    ScopedWinHandle stdout_read;
    ScopedWinHandle stdout_write;
    ScopedWinHandle stderr_read;
    ScopedWinHandle stderr_write;
    ScopedWinHandle nul_in;
    ScopedWinHandle nul_out;

    if (options.capture_stdout && !create_capture_pipe(stdout_read, stdout_write)) {
        result.error_message = "Failed to create stdout pipe: " + format_win32_error(GetLastError());
        return result;
    }
    if (options.capture_stderr && !create_capture_pipe(stderr_read, stderr_write)) {
        result.error_message = "Failed to create stderr pipe: " + format_win32_error(GetLastError());
        return result;
    }
    if (!open_nul_handle(GENERIC_READ, nul_in)) {
        result.error_message = "Failed to open NUL for stdin: " + format_win32_error(GetLastError());
        return result;
    }
    if ((!options.capture_stdout || !options.capture_stderr) &&
        !open_nul_handle(GENERIC_WRITE, nul_out)) {
        result.error_message = "Failed to open NUL for stdio: " + format_win32_error(GetLastError());
        return result;
    }

    HANDLE h_stdin = nul_in.get();
    HANDLE h_stdout = options.capture_stdout ? stdout_write.get() : nul_out.get();
    HANDLE h_stderr = options.capture_stderr ? stderr_write.get() : nul_out.get();

    // Mark only the explicit child std handles inheritable immediately before CreateProcessW.
    if (!mark_handle_inheritable(h_stdin) ||
        !mark_handle_inheritable(h_stdout) ||
        !mark_handle_inheritable(h_stderr)) {
        result.error_message =
                "Failed to configure handle inheritance: " + format_win32_error(GetLastError());
        return result;
    }

    std::vector<HANDLE> inherited_handles;
    inherited_handles.reserve(3);
    add_unique_handle(inherited_handles, h_stdin);
    add_unique_handle(inherited_handles, h_stdout);
    add_unique_handle(inherited_handles, h_stderr);

    // Fail closed if PROC_THREAD_ATTRIBUTE_HANDLE_LIST cannot be initialized.
    ScopedProcThreadAttrList attr_list;
    if (!attr_list.init(inherited_handles)) {
        result.error_message =
                "Failed to initialize PROC_THREAD_ATTRIBUTE_HANDLE_LIST: " +
                format_win32_error(GetLastError());
        return result;
    }

    STARTUPINFOEXW startup_ex{};
    startup_ex.StartupInfo.cb = sizeof(STARTUPINFOEXW);
    startup_ex.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    startup_ex.StartupInfo.hStdInput = h_stdin;
    startup_ex.StartupInfo.hStdOutput = h_stdout;
    startup_ex.StartupInfo.hStdError = h_stderr;
    startup_ex.lpAttributeList = attr_list.get();

    DWORD creation_flags = CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT;

    ScopedWinHandle job_handle;
    if (options.timeout_ms > 0) {
        HANDLE raw_job = CreateJobObjectW(nullptr, nullptr);
        if (raw_job != nullptr) {
            JOBOBJECT_EXTENDED_LIMIT_INFORMATION job_info{};
            job_info.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
            if (SetInformationJobObject(
                        raw_job,
                        JobObjectExtendedLimitInformation,
                        &job_info,
                        sizeof(job_info)
                )) {
                job_handle.reset(raw_job);
                creation_flags |= CREATE_SUSPENDED;
            } else {
                CloseHandle(raw_job);
            }
        }
    }

    const std::wstring& cwd_wide = options.working_directory.native();
    const wchar_t* cwd_ptr = cwd_wide.empty() ? nullptr : cwd_wide.c_str();

    PROCESS_INFORMATION pi{};
    const BOOL created = CreateProcessW(
            resolved_exe.c_str(),
            cmdline.data(),
            nullptr,
            nullptr,
            TRUE,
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
    const bool created_suspended = job_handle.valid();

    if (job_handle.valid()) {
        if (!AssignProcessToJobObject(job_handle.get(), proc_handle.get())) {
            job_handle.reset();
        }
    }
    ScopedWinChildGuard child_guard(proc_handle.get(), job_handle.get());
    if (created_suspended) {
        if (ResumeThread(thread_handle.get()) == static_cast<DWORD>(-1)) {
            result.error_message = "ResumeThread failed: " + format_win32_error(GetLastError());
            return result;
        }
    }
    result.launched = true;

    // Zero-thread fast path for single-stream unbounded capture (no deadlock possible).
    if (options.timeout_ms == 0 && (options.capture_stdout != options.capture_stderr)) {
        if (options.capture_stdout && stdout_read.valid()) {
            read_pipe_to_string(stdout_read.get(), options.max_output_bytes, result.stdout_text, nullptr);
        } else if (options.capture_stderr && stderr_read.valid()) {
            read_pipe_to_string(stderr_read.get(), options.max_output_bytes, result.stderr_text, nullptr);
        }
        const DWORD wait_rc = WaitForSingleObject(proc_handle.get(), INFINITE);
        if (wait_rc != WAIT_OBJECT_0) {
            result.error_message = "WaitForSingleObject failed: " + format_win32_error(GetLastError());
        } else {
            child_guard.disarm();
        }
        if (result.error_message.empty()) {
            DWORD exit_code = 0;
            if (GetExitCodeProcess(proc_handle.get(), &exit_code)) {
                result.exit_code = static_cast<int>(exit_code);
            }
        }
        return result;
    }

    const auto start_time = std::chrono::steady_clock::now();
    const auto deadline = start_time + std::chrono::milliseconds(options.timeout_ms);

    ScopedPipeReaders readers;
    if (options.capture_stdout && stdout_read.valid()) {
        readers.start_reader(stdout_read.get(), options.max_output_bytes, result.stdout_text);
    }
    if (options.capture_stderr && stderr_read.valid()) {
        readers.start_reader(stderr_read.get(), options.max_output_bytes, result.stderr_text);
    }

    DWORD wait_rc = WAIT_OBJECT_0;
    if (options.timeout_ms == 0) {
        wait_rc = WaitForSingleObject(proc_handle.get(), INFINITE);
    } else {
        // Clamp each wait slice to INFINITE - 1 so timeout_ms == UINT32_MAX never aliases INFINITE.
        constexpr long long kMaxSliceMs = static_cast<long long>(INFINITE - 1);
        for (;;) {
            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline) {
                wait_rc = WAIT_TIMEOUT;
                break;
            }
            const auto rem_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                    deadline - now
            ).count();
            const DWORD slice = static_cast<DWORD>(
                    (std::min)((std::max)(rem_ms, 1LL), kMaxSliceMs)
            );
            wait_rc = WaitForSingleObject(proc_handle.get(), slice);
            if (wait_rc != WAIT_TIMEOUT) {
                break;
            }
            if (std::chrono::steady_clock::now() >= deadline) {
                break;
            }
        }
    }

    if (wait_rc == WAIT_TIMEOUT) {
        result.timed_out = true;
        result.error_message = "Process timed out after " + std::to_string(options.timeout_ms) + " ms";
        if (job_handle.valid()) {
            TerminateJobObject(job_handle.get(), 1);
        }
        TerminateProcess(proc_handle.get(), 1);
        WaitForSingleObject(proc_handle.get(), 2000);
        readers.cancel_and_join();
        child_guard.disarm();
    } else if (wait_rc != WAIT_OBJECT_0) {
        result.error_message = "WaitForSingleObject failed: " + format_win32_error(GetLastError());
        readers.cancel_and_join();
    } else if (options.timeout_ms > 0) {
        if (!readers.wait_until(deadline)) {
            result.timed_out = true;
            result.error_message =
                    "Process output drain timed out after " + std::to_string(options.timeout_ms) + " ms";
            if (job_handle.valid()) {
                TerminateJobObject(job_handle.get(), 1);
            }
            readers.cancel_and_join();
        } else {
            readers.join_all();
        }
        child_guard.disarm();
    } else {
        readers.join_all();
        child_guard.disarm();
    }

    if (!result.timed_out) {
        DWORD exit_code = 0;
        if (GetExitCodeProcess(proc_handle.get(), &exit_code)) {
            result.exit_code = static_cast<int>(exit_code);
        }
    }
    return result;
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

pid_t waitpid_retrying(
        pid_t pid,
        int* status,
        int flags
) noexcept
{
    pid_t rc = -1;
    do {
        rc = ::waitpid(pid, status, flags);
    } while (rc < 0 && errno == EINTR);
    return rc;
}

// Relocate any FD <= STDERR_FILENO so redirecting 0/1/2 never clobbers pipes or preserves CLOEXEC.
bool ensure_fd_above_stderr(ScopedFd& fd) noexcept
{
    if (!fd.valid() || fd.get() > STDERR_FILENO) {
        return true;
    }
    const int relocated = ::fcntl(fd.get(), F_DUPFD_CLOEXEC, STDERR_FILENO + 1);
    if (relocated < 0) {
        return false;
    }
    fd.reset(relocated);
    return true;
}

bool create_cloexec_pipe(
        ScopedFd& read_end,
        ScopedFd& write_end
) noexcept
{
    int fds[2] = {-1, -1};
#if defined(__linux__) || defined(__ANDROID__)
    if (::pipe2(fds, O_CLOEXEC) != 0) {
        return false;
    }
    read_end.reset(fds[0]);
    write_end.reset(fds[1]);
#else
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
#endif
    if (!ensure_fd_above_stderr(read_end) || !ensure_fd_above_stderr(write_end)) {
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

bool dup2_clear_cloexec(
        int src_fd,
        int dst_fd
) noexcept
{
    if (src_fd == dst_fd) {
        const int flags = ::fcntl(dst_fd, F_GETFD, 0);
        if (flags < 0) {
            return false;
        }
        return ::fcntl(dst_fd, F_SETFD, flags & ~FD_CLOEXEC) == 0;
    }
    int rc = -1;
    do {
        rc = ::dup2(src_fd, dst_fd);
    } while (rc < 0 && errno == EINTR);
    return rc >= 0;
}

class ScopedChildProcess {
public:
    explicit ScopedChildProcess(pid_t pid) noexcept
        : pid_(pid)
    {
    }

    ~ScopedChildProcess() noexcept
    {
        if (pid_ > 0 && !reaped_) {
            (void)::kill(-pid_, SIGKILL);
            int st = 0;
            (void)waitpid_retrying(pid_, &st, 0);
        }
    }

    ScopedChildProcess(const ScopedChildProcess&) = delete;
    ScopedChildProcess& operator=(const ScopedChildProcess&) = delete;

    void mark_reaped() noexcept
    {
        reaped_ = true;
    }

private:
    pid_t pid_ = -1;
    bool reaped_ = false;
};

#if BAAS_HAS_POSIX_SPAWN
class ScopedSpawnFileActions {
public:
    ~ScopedSpawnFileActions() noexcept
    {
        if (initialized_) {
            (void)::posix_spawn_file_actions_destroy(&actions_);
        }
    }

    int init() noexcept
    {
        const int rc = ::posix_spawn_file_actions_init(&actions_);
        if (rc == 0) {
            initialized_ = true;
        }
        return rc;
    }

    [[nodiscard]] posix_spawn_file_actions_t* get() noexcept
    {
        return &actions_;
    }

private:
    posix_spawn_file_actions_t actions_{};
    bool initialized_ = false;
};

class ScopedSpawnAttr {
public:
    ~ScopedSpawnAttr() noexcept
    {
        if (initialized_) {
            (void)::posix_spawnattr_destroy(&attr_);
        }
    }

    int init_new_pgroup() noexcept
    {
        int rc = ::posix_spawnattr_init(&attr_);
        if (rc != 0) {
            return rc;
        }
        initialized_ = true;
        rc = ::posix_spawnattr_setflags(&attr_, POSIX_SPAWN_SETPGROUP);
        if (rc != 0) {
            return rc;
        }
        return ::posix_spawnattr_setpgroup(&attr_, 0);
    }

    [[nodiscard]] posix_spawnattr_t* get() noexcept
    {
        return &attr_;
    }

private:
    posix_spawnattr_t attr_{};
    bool initialized_ = false;
};
#endif

int spawn_via_fork_exec(
        const std::string& exe_utf8,
        bool has_slash,
        char* const* argv_ptrs,
        const std::filesystem::path& working_dir,
        int stdout_write_fd,
        int stderr_write_fd,
        pid_t& pid_out
)
{
    ScopedFd err_read;
    ScopedFd err_write;
    if (!create_cloexec_pipe(err_read, err_write)) {
        return errno != 0 ? errno : EIO;
    }

    const pid_t pid = ::fork();
    if (pid < 0) {
        return errno != 0 ? errno : EAGAIN;
    }
    if (pid == 0) {
        err_read.reset();
        auto fail_child = [&](int err_code) {
            const int code = err_code != 0 ? err_code : EIO;
            (void)::write(err_write.get(), &code, sizeof(code));
            ::_exit(127);
        };

        // Put child in its own process group so timeout kills the entire descendant tree.
        (void)::setpgid(0, 0);

        if (!working_dir.empty() && ::chdir(working_dir.c_str()) != 0) {
            fail_child(errno);
        }

        const int devnull_in = ::open("/dev/null", O_RDONLY);
        if (devnull_in < 0 || !dup2_clear_cloexec(devnull_in, STDIN_FILENO)) {
            fail_child(errno);
        }
        if (devnull_in > STDERR_FILENO) {
            ::close(devnull_in);
        }

        if (stdout_write_fd >= 0) {
            if (!dup2_clear_cloexec(stdout_write_fd, STDOUT_FILENO)) {
                fail_child(errno);
            }
        } else {
            const int devnull_out = ::open("/dev/null", O_WRONLY);
            if (devnull_out < 0 || !dup2_clear_cloexec(devnull_out, STDOUT_FILENO)) {
                fail_child(errno);
            }
            if (devnull_out > STDERR_FILENO) {
                ::close(devnull_out);
            }
        }

        if (stderr_write_fd >= 0) {
            if (!dup2_clear_cloexec(stderr_write_fd, STDERR_FILENO)) {
                fail_child(errno);
            }
        } else {
            const int devnull_err = ::open("/dev/null", O_WRONLY);
            if (devnull_err < 0 || !dup2_clear_cloexec(devnull_err, STDERR_FILENO)) {
                fail_child(errno);
            }
            if (devnull_err > STDERR_FILENO) {
                ::close(devnull_err);
            }
        }

        if (has_slash) {
            ::execv(exe_utf8.c_str(), argv_ptrs);
        } else {
            ::execvp(exe_utf8.c_str(), argv_ptrs);
        }
        fail_child(errno);
    }

    // Best-effort parent-side setpgid to close the fork-to-exec race window.
    (void)::setpgid(pid, pid);

    err_write.reset();
    int child_errno = 0;
    std::size_t total_read = 0;
    auto* dst = reinterpret_cast<char*>(&child_errno);
    while (total_read < sizeof(child_errno)) {
        const ssize_t n = ::read(
                err_read.get(),
                dst + total_read,
                sizeof(child_errno) - total_read
        );
        if (n > 0) {
            total_read += static_cast<std::size_t>(n);
        } else if (n == 0) {
            break;
        } else if (errno == EINTR) {
            continue;
        } else {
            break;
        }
    }
    if (total_read == sizeof(child_errno) && child_errno != 0) {
        int st = 0;
        (void)waitpid_retrying(pid, &st, 0);
        return child_errno;
    }

    pid_out = pid;
    return 0;
}

BAASProcessResult run_process_posix(
        const std::filesystem::path& executable,
        const std::vector<std::string>& args,
        const BAASProcessOptions& options
)
{
    BAASProcessResult result;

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

    const std::string& exe_utf8 = executable.native();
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
    int spawn_rc = 0;

#if BAAS_HAS_POSIX_SPAWN
    const bool can_use_posix_spawn =
            options.working_directory.empty() || static_cast<bool>(BAAS_HAS_POSIX_SPAWN_CHDIR);
    if (can_use_posix_spawn) {
        ScopedSpawnFileActions actions;
        ScopedSpawnAttr attr;
        spawn_rc = actions.init();
        if (spawn_rc == 0) {
            spawn_rc = attr.init_new_pgroup();
        }
        if (spawn_rc == 0) {
            spawn_rc = ::posix_spawn_file_actions_addopen(
                    actions.get(), STDIN_FILENO, "/dev/null", O_RDONLY, 0
            );
        }
#if BAAS_HAS_POSIX_SPAWN_CHDIR
        if (spawn_rc == 0 && !options.working_directory.empty()) {
            spawn_rc = ::posix_spawn_file_actions_addchdir_np(
                    actions.get(), options.working_directory.c_str()
            );
        }
#endif
        if (spawn_rc == 0) {
            spawn_rc = options.capture_stdout
                               ? ::posix_spawn_file_actions_adddup2(
                                         actions.get(), stdout_write.get(), STDOUT_FILENO
                                 )
                               : ::posix_spawn_file_actions_addopen(
                                         actions.get(), STDOUT_FILENO, "/dev/null", O_WRONLY, 0
                                 );
        }
        if (spawn_rc == 0) {
            spawn_rc = options.capture_stderr
                               ? ::posix_spawn_file_actions_adddup2(
                                         actions.get(), stderr_write.get(), STDERR_FILENO
                                 )
                               : ::posix_spawn_file_actions_addopen(
                                         actions.get(), STDERR_FILENO, "/dev/null", O_WRONLY, 0
                                 );
        }
        if (spawn_rc == 0) {
            spawn_rc = has_slash
                               ? ::posix_spawn(
                                         &pid, exe_utf8.c_str(), actions.get(), attr.get(),
                                         argv_ptrs.data(), environ
                                 )
                               : ::posix_spawnp(
                                         &pid, exe_utf8.c_str(), actions.get(), attr.get(),
                                         argv_ptrs.data(), environ
                                 );
        }
    } else
#endif
    {
        spawn_rc = spawn_via_fork_exec(
                exe_utf8,
                has_slash,
                argv_ptrs.data(),
                options.working_directory,
                options.capture_stdout ? stdout_write.get() : -1,
                options.capture_stderr ? stderr_write.get() : -1,
                pid
        );
    }

    stdout_write.reset();
    stderr_write.reset();

    if (spawn_rc != 0) {
        result.error_message =
                "Process spawn failed: " + std::generic_category().message(spawn_rc);
        return result;
    }

    ScopedChildProcess child_guard(pid);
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

    auto read_available = [&](ScopedFd& fd, std::string& out) noexcept {
        std::array<char, kPipeBufferBytes> buf;
        bool oom = false;
        for (;;) {
            const ssize_t n = ::read(fd.get(), buf.data(), buf.size());
            if (n > 0) {
                if (!oom && out.size() < options.max_output_bytes) {
                    const std::size_t rem = options.max_output_bytes - out.size();
                    const std::size_t take = std::min<std::size_t>(rem, static_cast<std::size_t>(n));
                    try {
                        out.append(buf.data(), take);
                    } catch (...) {
                        oom = true;
                    }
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

    auto poll_and_drain = [&](int poll_timeout_ms) {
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
        if (nfds == 0) {
            return false;
        }
        const int poll_rc = ::poll(pfds.data(), nfds, poll_timeout_ms);
        if (poll_rc > 0) {
            if (stdout_idx >= 0) {
                if ((pfds[stdout_idx].revents & POLLNVAL) != 0) {
                    stdout_read.reset();
                } else if ((pfds[stdout_idx].revents & (POLLIN | POLLHUP | POLLERR)) != 0) {
                    read_available(stdout_read, result.stdout_text);
                }
            }
            if (stderr_idx >= 0) {
                if ((pfds[stderr_idx].revents & POLLNVAL) != 0) {
                    stderr_read.reset();
                } else if ((pfds[stderr_idx].revents & (POLLIN | POLLHUP | POLLERR)) != 0) {
                    read_available(stderr_read, result.stderr_text);
                }
            }
        }
        return true;
    };

    while (!child_exited || stdout_read.valid() || stderr_read.valid()) {
        int poll_timeout_ms = 20;
        if (options.timeout_ms > 0) {
            const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - start_time
            ).count();
            const long long remaining = static_cast<long long>(options.timeout_ms) - elapsed;
            if (remaining <= 0) {
                // Drain any already-buffered pipe bytes before declaring timeout.
                (void)poll_and_drain(0);
                if (!child_exited) {
                    const pid_t w = waitpid_retrying(pid, &status, WNOHANG);
                    if (w == pid || (w < 0 && errno == ECHILD)) {
                        child_exited = true;
                        child_guard.mark_reaped();
                    }
                }
                if (child_exited && !stdout_read.valid() && !stderr_read.valid()) {
                    break;
                }
                result.timed_out = true;
                result.error_message =
                        "Process timed out after " + std::to_string(options.timeout_ms) + " ms";
                // Kill the entire process group regardless of child_exited to reap grandchildren.
                (void)::kill(-pid, SIGKILL);
                if (!child_exited) {
                    (void)waitpid_retrying(pid, &status, 0);
                    child_exited = true;
                    child_guard.mark_reaped();
                }
                break;
            }
            poll_timeout_ms = static_cast<int>(std::min<long long>(20, remaining));
        }

        if (!poll_and_drain(poll_timeout_ms) && !child_exited) {
            if (options.timeout_ms == 0) {
                const pid_t w = waitpid_retrying(pid, &status, 0);
                if (w == pid || (w < 0 && errno == ECHILD)) {
                    child_exited = true;
                    child_guard.mark_reaped();
                }
            } else {
                std::this_thread::sleep_for(std::chrono::milliseconds(std::min(poll_timeout_ms, 5)));
            }
        }

        if (!child_exited) {
            const pid_t w = waitpid_retrying(pid, &status, WNOHANG);
            if (w == pid || (w < 0 && errno == ECHILD)) {
                child_exited = true;
                child_guard.mark_reaped();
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
    std::wstring quoted;
    append_quoted_windows_arg(arg, quoted);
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

    using NativeChar = std::filesystem::path::value_type;
    if (executable.native().find(NativeChar{0}) != std::filesystem::path::string_type::npos) {
        result.error_message = "Executable path contains embedded NUL character";
        return result;
    }
    if (!options.working_directory.empty() &&
        options.working_directory.native().find(NativeChar{0}) !=
                std::filesystem::path::string_type::npos) {
        result.error_message = "Working directory contains embedded NUL character";
        return result;
    }
    for (const std::string& arg : args) {
        if (arg.find('\0') != std::string::npos) {
            result.error_message = "Process argument contains embedded NUL character";
            return result;
        }
    }

#ifdef _WIN32
    return run_process_windows(executable, args, options);
#else
    return run_process_posix(executable, args, options);
#endif
}

BAAS_NAMESPACE_END
