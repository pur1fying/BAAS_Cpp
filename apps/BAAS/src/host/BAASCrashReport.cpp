#include "host/BAASCrashReport.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <mutex>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <dbghelp.h>
#else
#include <fcntl.h>
#include <signal.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "HostOsUtil.h"
#include "host/BAASRuntimeInstanceLock.h"
#include "log/BAASLogSystem.h"
#include "utils/BAASTextUtil.h"

BAAS_NAMESPACE_BEGIN

namespace {

std::atomic<std::uint64_t> g_owner_seq{0};

#ifdef _WIN32
constexpr DWORD kCrashDumpWaitTimeoutMs = 15000U;
constexpr std::size_t kFixedPathCapacity = 1024U;
constexpr std::size_t kMaxPinnedDepth = 64U;

struct PinnedHandleStack {
    std::array<HANDLE, kMaxPinnedDepth> handles{};
    std::size_t count = 0;

    ~PinnedHandleStack() noexcept
    {
        while (count > 0) {
            --count;
            if (host_os::is_valid_win_handle(handles[count])) {
                CloseHandle(handles[count]);
            }
        }
    }

    bool push(HANDLE h) noexcept
    {
        if (count >= handles.size()) {
            CloseHandle(h);
            return false;
        }
        handles[count++] = h;
        return true;
    }

    [[nodiscard]] HANDLE back() const noexcept
    {
        return count > 0 ? handles[count - 1U] : INVALID_HANDLE_VALUE;
    }
};

bool copy_wide_path(const std::wstring& src, std::array<wchar_t, kFixedPathCapacity>& dst) noexcept
{
    if (src.empty() || src.size() + 1U > dst.size()) {
        return false;
    }
    std::wmemcpy(dst.data(), src.data(), src.size());
    dst[src.size()] = L'\0';
    return true;
}

void mark_delete_on_close(HANDLE file) noexcept
{
    FILE_DISPOSITION_INFO disposition{TRUE};
    (void)SetFileInformationByHandle(file, FileDispositionInfo, &disposition, sizeof(disposition));
}

// Zero-heap directory pinning & creation supporting arbitrary missing ancestor depth.
bool pin_dump_directory_no_heap(
        const wchar_t* dir_w,
        host_os::OwnerOnlySecurity& security,
        PinnedHandleStack& pinned
) noexcept
{
    if (dir_w == nullptr) {
        return false;
    }
    const std::size_t total_len = std::wcslen(dir_w);
    if (total_len < 3U || total_len >= kFixedPathCapacity ||
        dir_w[1] != L':' || (dir_w[2] != L'\\' && dir_w[2] != L'/')) {
        return false;
    }
    std::array<wchar_t, 4> root = {dir_w[0], L':', L'\\', L'\0'};
    const UINT drive_type = GetDriveTypeW(root.data());
    if (drive_type != DRIVE_FIXED && drive_type != DRIVE_RAMDISK) {
        return false;
    }

    std::array<wchar_t, kFixedPathCapacity> prefix{};
    prefix[0] = dir_w[0];
    prefix[1] = L':';
    prefix[2] = L'\\';
    std::size_t prefix_len = 3U;

    std::size_t pos = 3U;
    while (pos < total_len) {
        while (pos < total_len && (dir_w[pos] == L'\\' || dir_w[pos] == L'/')) {
            ++pos;
        }
        if (pos >= total_len) {
            break;
        }
        const std::size_t seg_start = pos;
        while (pos < total_len && dir_w[pos] != L'\\' && dir_w[pos] != L'/') {
            ++pos;
        }
        const std::size_t seg_len = pos - seg_start;
        if ((seg_len == 1U && dir_w[seg_start] == L'.') ||
            (seg_len == 2U && dir_w[seg_start] == L'.' && dir_w[seg_start + 1U] == L'.')) {
            return false;
        }
        if (prefix_len > 3U) {
            if (prefix_len + 1U >= prefix.size()) {
                return false;
            }
            prefix[prefix_len++] = L'\\';
        }
        if (prefix_len + seg_len >= prefix.size()) {
            return false;
        }
        std::wmemcpy(prefix.data() + prefix_len, dir_w + seg_start, seg_len);
        prefix_len += seg_len;
        prefix[prefix_len] = L'\0';

        std::size_t next_pos = pos;
        while (next_pos < total_len && (dir_w[next_pos] == L'\\' || dir_w[next_pos] == L'/')) {
            ++next_pos;
        }
        const DWORD access = FILE_READ_ATTRIBUTES | (next_pos >= total_len ? READ_CONTROL : 0);
        constexpr DWORD kShare = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
        constexpr DWORD kDirFlags = FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT;
        HANDLE raw = CreateFileW(prefix.data(), access, kShare, nullptr, OPEN_EXISTING, kDirFlags, nullptr);
        if (raw == INVALID_HANDLE_VALUE) {
            const DWORD err = GetLastError();
            if ((err != ERROR_FILE_NOT_FOUND && err != ERROR_PATH_NOT_FOUND) ||
                (!CreateDirectoryW(prefix.data(), &security.attributes) &&
                 GetLastError() != ERROR_ALREADY_EXISTS)) {
                return false;
            }
            raw = CreateFileW(prefix.data(), access, kShare, nullptr, OPEN_EXISTING, kDirFlags, nullptr);
            if (raw == INVALID_HANDLE_VALUE) {
                return false;
            }
        }
        BY_HANDLE_FILE_INFORMATION info{};
        if (!GetFileInformationByHandle(raw, &info) ||
            !(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ||
            (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
            CloseHandle(raw);
            return false;
        }
        if (!pinned.push(raw)) {
            return false;
        }
    }
    return pinned.count > 0 && security.is_private(pinned.back());
}

host_os::ScopedHandle create_private_new_file_no_heap(
        const wchar_t* path_w,
        host_os::OwnerOnlySecurity& security
) noexcept
{
    const HANDLE raw = CreateFileW(
            path_w,
            GENERIC_WRITE | READ_CONTROL | DELETE,
            0,
            &security.attributes,
            CREATE_NEW,
            FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT,
            nullptr
    );
    if (raw == INVALID_HANDLE_VALUE) {
        return host_os::ScopedHandle(nullptr);
    }
    host_os::ScopedHandle guard = host_os::adopt_win_handle(raw);
    if (!security.is_private(raw)) {
        mark_delete_on_close(raw);
        return host_os::ScopedHandle(nullptr);
    }
    return guard;
}

// Process-lifetime immortal control block: never destroyed, so concurrent SEH / terminate
// handlers can never UAF or wait on closed/recycled event handles during uninstall().
struct Win32CrashControlBlock {
    std::mutex lifecycle_mutex;
    std::atomic<bool> installed{false};
    std::atomic<bool> reporting{false};
    std::atomic<DWORD> worker_tid{0};
    std::uint64_t active_owner_id = 0;

    host_os::OwnerOnlySecurity security{};
    bool security_ready = false;
    bool flush_log_tail_after_dump = true;
    std::array<wchar_t, kFixedPathCapacity> dump_dir_w{};
    std::array<wchar_t, kFixedPathCapacity> dump_path_w{};
    std::array<wchar_t, kFixedPathCapacity> tail_log_path_w{};
    std::filesystem::path tail_log_path;

    HMODULE dbghelp_module = nullptr;
    decltype(&MiniDumpWriteDump) write_dump = nullptr;
    HANDLE request_event = nullptr;
    HANDLE stop_event = nullptr;
    HANDLE finished_event = nullptr;

    MINIDUMP_EXCEPTION_INFORMATION fault{};
    bool has_fault_pointers = false;
    std::thread worker;
    LPTOP_LEVEL_EXCEPTION_FILTER previous_filter = nullptr;
    UINT previous_error_mode = 0;
    bool error_mode_saved = false;
    std::terminate_handler previous_terminate = nullptr;
    bool terminate_installed = false;

    static Win32CrashControlBlock& instance() noexcept
    {
        static auto* block = new Win32CrashControlBlock();
        return *block;
    }

    static void trigger_dump(EXCEPTION_POINTERS* exception_pointers) noexcept
    {
        Win32CrashControlBlock& cb = instance();
        if (!cb.installed.load(std::memory_order_acquire)) {
            return;
        }
        if (GetCurrentThreadId() == cb.worker_tid.load(std::memory_order_acquire)) {
            SetEvent(cb.finished_event);
            return;
        }
        bool expected = false;
        if (!cb.reporting.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
            WaitForSingleObject(cb.finished_event, kCrashDumpWaitTimeoutMs);
            return;
        }
        if (!cb.installed.load(std::memory_order_acquire)) {
            SetEvent(cb.finished_event);
            cb.reporting.store(false, std::memory_order_release);
            return;
        }
        cb.fault = {GetCurrentThreadId(), exception_pointers, FALSE};
        cb.has_fault_pointers = (exception_pointers != nullptr);
        if (SetEvent(cb.request_event)) {
            WaitForSingleObject(cb.finished_event, kCrashDumpWaitTimeoutMs);
        }
    }

    static LONG WINAPI unhandled_exception_filter(EXCEPTION_POINTERS* error) noexcept
    {
        trigger_dump(error);
        return EXCEPTION_EXECUTE_HANDLER;
    }

    static void terminate_handler() noexcept
    {
        CONTEXT ctx{};
        RtlCaptureContext(&ctx);
        EXCEPTION_RECORD rec{};
        rec.ExceptionCode = 0xE0424154U;
        rec.ExceptionFlags = EXCEPTION_NONCONTINUABLE;
        EXCEPTION_POINTERS ptrs{&rec, &ctx};
        trigger_dump(&ptrs);
        ::_exit(3);
    }

    void worker_main() noexcept
    {
        worker_tid.store(GetCurrentThreadId(), std::memory_order_release);
        // request_event MUST be index 0 so an in-flight crash request beats stop_event.
        const std::array<HANDLE, 2> events = {request_event, stop_event};
        if (WaitForMultipleObjects(2U, events.data(), FALSE, INFINITE) == WAIT_OBJECT_0) {
            if (security_ready && write_dump != nullptr) {
                PinnedHandleStack pinned;
                if (pin_dump_directory_no_heap(dump_dir_w.data(), security, pinned)) {
                    bool dump_ok = false;
                    if (auto dmp = create_private_new_file_no_heap(dump_path_w.data(), security)) {
                        constexpr auto kDumpType = static_cast<MINIDUMP_TYPE>(
                                MiniDumpFilterMemory | MiniDumpFilterModulePaths |
                                MiniDumpWithoutOptionalData
                        );
                        dump_ok = write_dump(GetCurrentProcess(), GetCurrentProcessId(), dmp.get(),
                                             kDumpType, has_fault_pointers ? &fault : nullptr,
                                             nullptr, nullptr) != FALSE;
                        if (!dump_ok) {
                            mark_delete_on_close(dmp.get());
                        }
                    }
                    // CRITICAL ORDER: flush owner-only .tail.jsonl strictly AFTER .dmp completes.
                    if (dump_ok && flush_log_tail_after_dump && BAASLogSystem::is_initialized()) {
                        bool tail_ready = false;
                        {
                            auto tail = create_private_new_file_no_heap(tail_log_path_w.data(), security);
                            tail_ready = static_cast<bool>(tail);
                        }
                        if (tail_ready && !BAASLogSystem::emergency_flush_to(tail_log_path)) {
                            DeleteFileW(tail_log_path_w.data());
                        }
                    }
                }
            }
            SetEvent(finished_event);
        }
        worker_tid.store(0, std::memory_order_release);
    }

    bool ensure_resources_locked() noexcept
    {
        if (dbghelp_module == nullptr) {
            std::array<wchar_t, MAX_PATH> sys_dir{};
            const UINT len = GetSystemDirectoryW(sys_dir.data(), static_cast<UINT>(sys_dir.size()));
            if (len == 0 || len >= sys_dir.size()) {
                return false;
            }
            std::array<wchar_t, MAX_PATH + 32> dbghelp_path{};
            std::wmemcpy(dbghelp_path.data(), sys_dir.data(), len);
            const wchar_t suffix[] = L"\\dbghelp.dll";
            std::wmemcpy(dbghelp_path.data() + len, suffix, sizeof(suffix) / sizeof(wchar_t));
            dbghelp_module = LoadLibraryExW(dbghelp_path.data(), nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
            if (dbghelp_module != nullptr) {
                write_dump = reinterpret_cast<decltype(&MiniDumpWriteDump)>(
                        GetProcAddress(dbghelp_module, "MiniDumpWriteDump")
                );
            }
        }
        if (write_dump == nullptr) {
            return false;
        }
        if (request_event == nullptr) {
            request_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        }
        if (stop_event == nullptr) {
            stop_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        }
        if (finished_event == nullptr) {
            finished_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        }
        return request_event != nullptr && stop_event != nullptr && finished_event != nullptr;
    }

    void uninstall_locked() noexcept
    {
        if (installed.load(std::memory_order_acquire)) {
            if (terminate_installed) {
                std::set_terminate(previous_terminate);
                previous_terminate = nullptr;
                terminate_installed = false;
            }
            SetUnhandledExceptionFilter(previous_filter);
            previous_filter = nullptr;
            if (error_mode_saved) {
                SetErrorMode(previous_error_mode);
                error_mode_saved = false;
            }
            installed.store(false, std::memory_order_release);
        }
        if (stop_event != nullptr) {
            SetEvent(stop_event);
        }
        if (worker.joinable()) {
            worker.join();
        }
        if (reporting.load(std::memory_order_acquire) && finished_event != nullptr) {
            SetEvent(finished_event);
        }
        active_owner_id = 0;
    }
};
#else
constexpr std::array<int, 5> kPosixFatalSignals = {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT};

void posix_fatal_signal_handler(int sig) noexcept
{
    auto msg = std::to_array("BAAS_APP fatal signal 00\n");
    const int clamped = (sig >= 0 && sig < 100) ? sig : 0;
    msg[msg.size() - 4U] = static_cast<char>('0' + clamped / 10);
    msg[msg.size() - 3U] = static_cast<char>('0' + clamped % 10);
    struct stat status{};
    if (::fstat(STDERR_FILENO, &status) == 0) {
        if (S_ISFIFO(status.st_mode) || S_ISSOCK(status.st_mode)) {
            const int flags = ::fcntl(STDERR_FILENO, F_GETFL);
            if (flags >= 0 && ::fcntl(STDERR_FILENO, F_SETFL, flags | O_NONBLOCK) == 0) {
                const ssize_t ignored = ::write(STDERR_FILENO, msg.data(), msg.size() - 1U);
                (void)ignored;
                (void)::fcntl(STDERR_FILENO, F_SETFL, flags);
            }
        } else {
            const ssize_t ignored = ::write(STDERR_FILENO, msg.data(), msg.size() - 1U);
            (void)ignored;
        }
    }
    ::_exit(128 + sig);
}

void posix_terminate_handler() noexcept { std::abort(); }

struct PosixCrashControlBlock {
    std::mutex lifecycle_mutex;
    bool installed = false;
    std::uint64_t active_owner_id = 0;
    std::array<struct sigaction, kPosixFatalSignals.size()> previous_actions{};
    std::terminate_handler previous_terminate = nullptr;
    bool terminate_installed = false;

    static PosixCrashControlBlock& instance() noexcept
    {
        static auto* block = new PosixCrashControlBlock();
        return *block;
    }

    void uninstall_locked() noexcept
    {
        if (!installed) {
            return;
        }
        if (terminate_installed) {
            std::set_terminate(previous_terminate);
            previous_terminate = nullptr;
            terminate_installed = false;
        }
        for (std::size_t i = 0; i < kPosixFatalSignals.size(); ++i) {
            (void)sigaction(kPosixFatalSignals[i], &previous_actions[i], nullptr);
        }
        installed = false;
        active_owner_id = 0;
    }
};
#endif

} // namespace

BAASCrashReport::BAASCrashReport(const BAASCrashReportConfig& config)
{
    (void)install(config);
}

BAASCrashReport::~BAASCrashReport() noexcept
{
    uninstall();
}

bool BAASCrashReport::install(const BAASCrashReportConfig& config) noexcept
{
    uninstall();
    try {
        const std::uint64_t next_id = g_owner_seq.fetch_add(1, std::memory_order_acq_rel) + 1U;
#ifdef _WIN32
        std::filesystem::path dir =
                config.dump_dir.empty() ? (baas_private_runtime_root() / "crash") : config.dump_dir;
        dir = std::filesystem::absolute(dir).lexically_normal();
        if (!dir.has_filename() && dir.has_parent_path()) {
            dir = dir.parent_path();
        }
        if (config.max_dump_files > 0) {
            (void)prune_old_dumps(dir, config.max_dump_files);
        }
        const std::string base = std::to_string(GetCurrentProcessId()) + "-" +
                                 std::to_string(GetTickCount64()) + "-" + std::to_string(next_id);
        const std::filesystem::path dump_path = dir / (base + ".dmp");
        const std::filesystem::path tail_path = dir / (base + ".tail.jsonl");

        Win32CrashControlBlock& cb = Win32CrashControlBlock::instance();
        std::lock_guard<std::mutex> lock(cb.lifecycle_mutex);
        if (cb.installed.load(std::memory_order_acquire)) {
            cb.uninstall_locked();
        }
        if (!cb.ensure_resources_locked() ||
            !copy_wide_path(dir.wstring(), cb.dump_dir_w) ||
            !copy_wide_path(dump_path.wstring(), cb.dump_path_w) ||
            !copy_wide_path(tail_path.wstring(), cb.tail_log_path_w)) {
            return false;
        }
        cb.tail_log_path = tail_path;
        cb.flush_log_tail_after_dump = config.flush_log_tail_after_dump;
        cb.security_ready = cb.security.initialize();
        cb.reporting.store(false, std::memory_order_release);
        ResetEvent(cb.request_event);
        ResetEvent(cb.stop_event);
        ResetEvent(cb.finished_event);
        cb.previous_error_mode = SetErrorMode(GetErrorMode() | SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
        cb.error_mode_saved = true;
        cb.worker = std::thread([&cb]() { cb.worker_main(); });
        cb.active_owner_id = next_id;
        cb.installed.store(true, std::memory_order_release);
        cb.previous_filter = SetUnhandledExceptionFilter(Win32CrashControlBlock::unhandled_exception_filter);
        if (config.install_terminate_handler) {
            cb.previous_terminate = std::set_terminate(Win32CrashControlBlock::terminate_handler);
            cb.terminate_installed = true;
        }
#else
        PosixCrashControlBlock& cb = PosixCrashControlBlock::instance();
        std::lock_guard<std::mutex> lock(cb.lifecycle_mutex);
        if (cb.installed) {
            cb.uninstall_locked();
        }
        struct sigaction action{};
        action.sa_handler = posix_fatal_signal_handler;
        action.sa_flags = SA_RESETHAND;
        sigemptyset(&action.sa_mask);
        sigaddset(&action.sa_mask, SIGPIPE);
        for (std::size_t i = 0; i < kPosixFatalSignals.size(); ++i) {
            (void)sigaction(kPosixFatalSignals[i], &action, &cb.previous_actions[i]);
        }
        if (config.install_terminate_handler) {
            cb.previous_terminate = std::set_terminate(posix_terminate_handler);
            cb.terminate_installed = true;
        }
        cb.active_owner_id = next_id;
        cb.installed = true;
#endif
        owner_id_ = next_id;
        return true;
    } catch (...) {
        uninstall();
        return false;
    }
}

void BAASCrashReport::uninstall() noexcept
{
    if (owner_id_ == 0) {
        return;
    }
    const std::uint64_t my_id = owner_id_;
    owner_id_ = 0;
#ifdef _WIN32
    Win32CrashControlBlock& cb = Win32CrashControlBlock::instance();
#else
    PosixCrashControlBlock& cb = PosixCrashControlBlock::instance();
#endif
    std::lock_guard<std::mutex> lock(cb.lifecycle_mutex);
    if (cb.active_owner_id == my_id) {
        cb.uninstall_locked();
    }
}

std::size_t BAASCrashReport::prune_old_dumps(
        const std::filesystem::path& dump_dir,
        std::size_t max_files
) noexcept
{
    if (dump_dir.empty() || max_files == 0) {
        return 0;
    }
    try {
        std::error_code ec;
        const auto dir_status = std::filesystem::symlink_status(dump_dir, ec);
        if (ec || !std::filesystem::is_directory(dir_status) ||
            std::filesystem::is_symlink(dir_status)) {
            return 0;
        }
#ifdef _WIN32
        if (host_os::is_reparse_point_win(dump_dir.c_str())) {
            return 0;
        }
#endif
        struct DumpEntry {
            std::filesystem::file_time_type mtime;
            std::string name;
            std::filesystem::path path;
        };
        std::vector<DumpEntry> dumps;
        for (const auto& entry : std::filesystem::directory_iterator(dump_dir, ec)) {
            if (ec) {
                break;
            }
            std::error_code item_ec;
            const auto st = entry.symlink_status(item_ec);
            const std::filesystem::path p = entry.path();
            if (item_ec || std::filesystem::is_symlink(st) ||
                !std::filesystem::is_regular_file(st) || p.extension() != ".dmp") {
                continue;
            }
            const auto mtime = std::filesystem::last_write_time(p, item_ec);
            if (!item_ec) {
                dumps.push_back(DumpEntry{mtime, BAASTextUtil::path_to_utf8(p.filename()), p});
            }
        }
        if (dumps.size() <= max_files) {
            return 0;
        }
        std::sort(dumps.begin(), dumps.end(), [](const DumpEntry& a, const DumpEntry& b) {
            return a.mtime != b.mtime ? (a.mtime < b.mtime) : (a.name < b.name);
        });

        std::size_t pruned = 0;
        const std::size_t to_remove = dumps.size() - max_files;
        for (std::size_t i = 0; i < to_remove; ++i) {
            std::error_code rm_ec;
            if (std::filesystem::remove(dumps[i].path, rm_ec) && !rm_ec) {
                ++pruned;
                std::filesystem::path tail = dumps[i].path;
                tail.replace_extension(".tail.jsonl");
                const auto tail_st = std::filesystem::symlink_status(tail, rm_ec);
                if (!rm_ec && std::filesystem::is_regular_file(tail_st) &&
                    !std::filesystem::is_symlink(tail_st)) {
                    (void)std::filesystem::remove(tail, rm_ec);
                }
            }
        }
        return pruned;
    } catch (...) {
        return 0;
    }
}

BAAS_NAMESPACE_END
