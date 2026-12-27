#include "host/BAASCrashReport.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdlib>
#include <exception>
#include <string>
#include <system_error>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <aclapi.h>
#include <dbghelp.h>
#else
#include <fcntl.h>
#include <signal.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "host/BAASRuntimeInstanceLock.h"
#include "log/BAASLogSystem.h"
#include "utils/BAASTextUtil.h"

BAAS_NAMESPACE_BEGIN

namespace {

#ifdef _WIN32
using ScopedHandle = std::unique_ptr<void, decltype(&CloseHandle)>;
using ScopedLocalMemory = std::unique_ptr<std::remove_pointer_t<HLOCAL>, decltype(&LocalFree)>;
using ScopedModule = std::unique_ptr<std::remove_pointer_t<HMODULE>, decltype(&FreeLibrary)>;

struct CrashDumpSecurity {
    alignas(TOKEN_USER) std::array<std::byte, sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE> user{};
    alignas(ACL) std::array<std::byte, sizeof(ACL) + sizeof(ACCESS_ALLOWED_ACE) + SECURITY_MAX_SID_SIZE> acl{};
    SECURITY_DESCRIPTOR descriptor{};
    SECURITY_ATTRIBUTES attributes{sizeof(SECURITY_ATTRIBUTES), &descriptor, FALSE};

    bool initialize() noexcept
    {
        HANDLE raw_token = nullptr;
        if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &raw_token)) {
            return false;
        }
        const ScopedHandle token(raw_token, CloseHandle);
        DWORD size = 0;
        if (!GetTokenInformation(
                    token.get(),
                    TokenUser,
                    user.data(),
                    static_cast<DWORD>(user.size()),
                    &size
            )) {
            return false;
        }
        const auto sid = reinterpret_cast<const TOKEN_USER*>(user.data())->User.Sid;
        const auto permissions = reinterpret_cast<PACL>(acl.data());
        return InitializeAcl(permissions, static_cast<DWORD>(acl.size()), ACL_REVISION) &&
               AddAccessAllowedAce(permissions, ACL_REVISION, FILE_ALL_ACCESS, sid) &&
               InitializeSecurityDescriptor(&descriptor, SECURITY_DESCRIPTOR_REVISION) &&
               SetSecurityDescriptorOwner(&descriptor, sid, FALSE) &&
               SetSecurityDescriptorDacl(&descriptor, TRUE, permissions, FALSE) &&
               SetSecurityDescriptorControl(&descriptor, SE_DACL_PROTECTED, SE_DACL_PROTECTED);
    }

    bool is_private(const ScopedHandle& handle) const noexcept
    {
        PSID owner = nullptr;
        PACL permissions = nullptr;
        PSECURITY_DESCRIPTOR raw = nullptr;
        if (GetSecurityInfo(
                    handle.get(),
                    SE_FILE_OBJECT,
                    OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION,
                    &owner,
                    nullptr,
                    &permissions,
                    nullptr,
                    &raw
            ) != ERROR_SUCCESS) {
            return false;
        }
        const ScopedLocalMemory security(static_cast<HLOCAL>(raw), LocalFree);
        SECURITY_DESCRIPTOR_CONTROL control{};
        DWORD revision = 0;
        LPVOID entry = nullptr;
        const auto sid = reinterpret_cast<const TOKEN_USER*>(user.data())->User.Sid;
        if (!GetSecurityDescriptorControl(raw, &control, &revision) ||
            !(control & SE_DACL_PROTECTED) || !owner || !EqualSid(owner, sid) ||
            !permissions || permissions->AceCount != 1 || !GetAce(permissions, 0, &entry)) {
            return false;
        }
        const auto ace = static_cast<ACCESS_ALLOWED_ACE*>(entry);
        return ace->Header.AceType == ACCESS_ALLOWED_ACE_TYPE && ace->Header.AceFlags == 0 &&
               ace->Mask == FILE_ALL_ACCESS && EqualSid(&ace->SidStart, sid);
    }
};

// Pin every path component without following junctions/reparse points and never trust inherited ACLs.
bool pin_dump_directory(
        const std::filesystem::path& directory,
        CrashDumpSecurity& security,
        std::vector<ScopedHandle>& pinned
)
{
    auto path = directory.root_path();
    if (path.native().size() != 3 || path.native()[1] != L':' ||
        GetDriveTypeW(path.c_str()) != DRIVE_FIXED) {
        return false;
    }
    const auto runtime = directory.parent_path();
    const auto base = runtime.parent_path();
    for (const auto& component : directory.relative_path()) {
        if (component == L"." || component == L"..") {
            return false;
        }
        path /= component;
        if ((path == base || path == runtime || path == directory) &&
            !CreateDirectoryW(path.c_str(), &security.attributes) &&
            GetLastError() != ERROR_ALREADY_EXISTS) {
            return false;
        }
        const DWORD access = FILE_READ_ATTRIBUTES | (path == directory ? READ_CONTROL : 0);
        const HANDLE raw = CreateFileW(
                path.c_str(),
                access,
                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                nullptr,
                OPEN_EXISTING,
                FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT,
                nullptr
        );
        if (raw == INVALID_HANDLE_VALUE) {
            return false;
        }
        ScopedHandle guard(raw, CloseHandle);
        BY_HANDLE_FILE_INFORMATION info{};
        if (!GetFileInformationByHandle(raw, &info) ||
            !(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ||
            (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
            return false;
        }
        pinned.push_back(std::move(guard));
    }
    return !pinned.empty() && security.is_private(pinned.back());
}

bool save_minidump_first(
        decltype(MiniDumpWriteDump)& write_dump,
        const std::filesystem::path& dump_path,
        MINIDUMP_EXCEPTION_INFORMATION* fault_info
)
{
    CrashDumpSecurity security;
    std::vector<ScopedHandle> pinned;
    if (!security.initialize() || !pin_dump_directory(dump_path.parent_path(), security, pinned)) {
        return false;
    }
    const HANDLE file = CreateFileW(
            dump_path.c_str(),
            GENERIC_WRITE | READ_CONTROL | DELETE,
            0,
            &security.attributes,
            CREATE_NEW,
            FILE_FLAG_OPEN_REPARSE_POINT,
            nullptr
    );
    if (file == INVALID_HANDLE_VALUE) {
        return false;
    }
    const ScopedHandle guard(file, CloseHandle);
    FILE_DISPOSITION_INFO disposition{TRUE};
    if (!SetFileInformationByHandle(file, FileDispositionInfo, &disposition, sizeof(disposition)) ||
        !security.is_private(guard)) {
        return false;
    }

    constexpr auto dump_type = static_cast<MINIDUMP_TYPE>(
            MiniDumpFilterMemory | MiniDumpFilterModulePaths | MiniDumpWithoutOptionalData
    );
    if (!write_dump(
                GetCurrentProcess(),
                GetCurrentProcessId(),
                file,
                dump_type,
                fault_info,
                nullptr,
                nullptr
        )) {
        return false;
    }

    disposition.DeleteFile = FALSE;
    (void)SetFileInformationByHandle(file, FileDispositionInfo, &disposition, sizeof(disposition));
    return true;
}
#else
constexpr std::array<int, 5> kPosixFatalSignals = {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT};

void posix_fatal_signal_handler(int sig) noexcept
{
    // Strictly async-signal-safe: fixed stack buffer + non-blocking write(2) on pipe stderr.
    auto msg = std::to_array("BAAS_APP fatal signal 00\n");
    const int clamped = (sig >= 0 && sig < 100) ? sig : 0;
    msg[msg.size() - 4] = static_cast<char>('0' + clamped / 10);
    msg[msg.size() - 3] = static_cast<char>('0' + clamped % 10);
    struct stat status{};
    if (::fstat(STDERR_FILENO, &status) == 0 && S_ISFIFO(status.st_mode)) {
        const int flags = ::fcntl(STDERR_FILENO, F_GETFL);
        if (flags >= 0 && ::fcntl(STDERR_FILENO, F_SETFL, flags | O_NONBLOCK) == 0) {
            const ssize_t ignored = ::write(STDERR_FILENO, msg.data(), msg.size() - 1U);
            (void)ignored;
            (void)::fcntl(STDERR_FILENO, F_SETFL, flags);
        }
    }
    ::_exit(128 + sig);
}
#endif

} // namespace

struct BAASCrashReport::Impl {
    bool installed = false;
    BAASCrashReportConfig config;
    std::filesystem::path dump_path;
    std::filesystem::path tail_log_path;
    std::terminate_handler previous_terminate = nullptr;
    bool terminate_installed = false;

#ifdef _WIN32
    ScopedModule library{nullptr, FreeLibrary};
    ScopedHandle request_event{nullptr, CloseHandle};
    ScopedHandle stop_event{nullptr, CloseHandle};
    ScopedHandle finished_event{nullptr, CloseHandle};
    MINIDUMP_EXCEPTION_INFORMATION fault{};
    bool has_fault_pointers = false;
    std::atomic_flag reporting = ATOMIC_FLAG_INIT;
    LPTOP_LEVEL_EXCEPTION_FILTER previous_filter = nullptr;
    std::thread worker;
#else
    std::array<struct sigaction, kPosixFatalSignals.size()> previous_actions{};
#endif

    // Non-owning active pointer strictly for OS-level SEH / std::set_terminate C callbacks.
    // Always cleared deterministically in BAASCrashReport::uninstall() before Impl destruction.
    static inline std::atomic<Impl*> active_instance{nullptr};

#ifdef _WIN32
    static void trigger_win32_dump(
            Impl* active,
            EXCEPTION_POINTERS* exception_pointers
    ) noexcept
    {
        if (active == nullptr || active->reporting.test_and_set()) {
            return;
        }
        active->fault = {GetCurrentThreadId(), exception_pointers, FALSE};
        active->has_fault_pointers = (exception_pointers != nullptr);
        if (active->request_event && SetEvent(active->request_event.get())) {
            WaitForSingleObject(active->finished_event.get(), 3000);
        }
    }

    static LONG WINAPI win32_unhandled_exception_filter(EXCEPTION_POINTERS* error) noexcept
    {
        trigger_win32_dump(active_instance.load(std::memory_order_acquire), error);
        return EXCEPTION_EXECUTE_HANDLER;
    }

    static void win32_terminate_handler() noexcept
    {
        auto* active = active_instance.load(std::memory_order_acquire);
        if (active != nullptr) {
            CONTEXT ctx{};
            RtlCaptureContext(&ctx);
            EXCEPTION_RECORD rec{};
            rec.ExceptionCode = 0xE0424154U;
            rec.ExceptionFlags = EXCEPTION_NONCONTINUABLE;
            EXCEPTION_POINTERS ptrs{&rec, &ctx};
            trigger_win32_dump(active, &ptrs);
        }
        ::_exit(3);
    }
#else
    static void posix_terminate_handler() noexcept
    {
        std::abort();
    }
#endif
};

BAASCrashReport::BAASCrashReport()
    : impl_(std::make_unique<Impl>())
{
}

BAASCrashReport::BAASCrashReport(const BAASCrashReportConfig& config)
    : impl_(std::make_unique<Impl>())
{
    (void)install(config);
}

BAASCrashReport::~BAASCrashReport() noexcept
{
    uninstall();
}

BAASCrashReport::BAASCrashReport(BAASCrashReport&& other) noexcept
    : impl_(std::move(other.impl_))
{
}

BAASCrashReport& BAASCrashReport::operator=(BAASCrashReport&& other) noexcept
{
    if (this != &other) {
        uninstall();
        impl_ = std::move(other.impl_);
    }
    return *this;
}

bool BAASCrashReport::install(const BAASCrashReportConfig& config) noexcept
{
    if (!impl_) {
        impl_ = std::make_unique<Impl>();
    }
    if (impl_->installed) {
        uninstall();
    }

    try {
        impl_->config = config;
        std::filesystem::path dir;
#ifdef _WIN32
        dir = config.dump_dir.empty() ? (baas_private_runtime_root() / "crash") : config.dump_dir;
#else
        if (!config.dump_dir.empty()) {
            dir = config.dump_dir;
        } else {
            try {
                dir = baas_private_runtime_root() / "crash";
            } catch (...) {
                // POSIX fatal signal reporting writes only to pipe stderr; unset HOME is allowed.
            }
        }
#endif
        if (!dir.empty()) {
            dir = std::filesystem::absolute(dir).lexically_normal();
            if (!dir.has_filename() && dir.has_parent_path()) {
                dir = dir.parent_path();
            }
            if (config.max_dump_files > 0) {
                (void)prune_old_dumps(dir, config.max_dump_files);
            }
        }

#ifdef _WIN32
        SetErrorMode(GetErrorMode() | SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);

        const std::string base_name =
                std::to_string(GetCurrentProcessId()) + "-" + std::to_string(GetTickCount64());
        impl_->dump_path = dir / (base_name + ".dmp");
        impl_->tail_log_path = dir / (base_name + ".tail.jsonl");

        std::array<wchar_t, MAX_PATH> sys_dir{};
        const UINT sys_len = GetSystemDirectoryW(sys_dir.data(), static_cast<UINT>(sys_dir.size()));
        if (sys_len == 0 || sys_len >= sys_dir.size()) {
            return false;
        }
        const std::filesystem::path dbghelp_path =
                std::filesystem::path(sys_dir.data()) / L"dbghelp.dll";
        impl_->library.reset(
                LoadLibraryExW(dbghelp_path.c_str(), nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32)
        );
        if (!impl_->library) {
            return false;
        }
        const auto write_dump = reinterpret_cast<decltype(&MiniDumpWriteDump)>(
                GetProcAddress(impl_->library.get(), "MiniDumpWriteDump")
        );
        impl_->request_event.reset(CreateEventW(nullptr, FALSE, FALSE, nullptr));
        impl_->stop_event.reset(CreateEventW(nullptr, TRUE, FALSE, nullptr));
        impl_->finished_event.reset(CreateEventW(nullptr, TRUE, FALSE, nullptr));
        if (!write_dump || !impl_->request_event || !impl_->stop_event || !impl_->finished_event) {
            uninstall();
            return false;
        }

        impl_->reporting.clear();
        Impl* raw_impl = impl_.get();
        impl_->worker = std::thread([raw_impl, write_dump]() {
            const std::array<HANDLE, 2> events = {
                    raw_impl->stop_event.get(),
                    raw_impl->request_event.get()
            };
            const DWORD waited = WaitForMultipleObjects(
                    static_cast<DWORD>(events.size()),
                    events.data(),
                    FALSE,
                    INFINITE
            );
            if (waited != WAIT_OBJECT_0 + 1) {
                return;
            }
            try {
                // CRITICAL ORDER: write .dmp FIRST; strictly AFTER .dmp completes, flush tail log.
                MINIDUMP_EXCEPTION_INFORMATION* fault_ptr =
                        raw_impl->has_fault_pointers ? &raw_impl->fault : nullptr;
                const bool dump_ok = save_minidump_first(*write_dump, raw_impl->dump_path, fault_ptr);
                if (dump_ok && raw_impl->config.flush_log_tail_after_dump) {
                    (void)BAASLogSystem::emergency_flush_to(raw_impl->tail_log_path);
                }
                if (dump_ok && raw_impl->config.max_dump_files > 0) {
                    (void)BAASCrashReport::prune_old_dumps(
                            raw_impl->dump_path.parent_path(),
                            raw_impl->config.max_dump_files
                    );
                }
            } catch (...) {
            }
            SetEvent(raw_impl->finished_event.get());
        });

        Impl::active_instance.store(impl_.get(), std::memory_order_release);
        impl_->previous_filter =
                SetUnhandledExceptionFilter(Impl::win32_unhandled_exception_filter);
        if (config.install_terminate_handler) {
            impl_->previous_terminate = std::set_terminate(Impl::win32_terminate_handler);
            impl_->terminate_installed = true;
        }
#else
        const std::string base_name = std::to_string(static_cast<long long>(::getpid()));
        if (!dir.empty()) {
            impl_->dump_path = dir / (base_name + ".dmp");
            impl_->tail_log_path = dir / (base_name + ".tail.jsonl");
        } else {
            impl_->dump_path.clear();
            impl_->tail_log_path.clear();
        }

        struct sigaction action{};
        action.sa_handler = posix_fatal_signal_handler;
        action.sa_flags = SA_RESETHAND;
        sigemptyset(&action.sa_mask);
        sigaddset(&action.sa_mask, SIGPIPE);
        for (std::size_t i = 0; i < kPosixFatalSignals.size(); ++i) {
            (void)sigaction(kPosixFatalSignals[i], &action, &impl_->previous_actions[i]);
        }
        Impl::active_instance.store(impl_.get(), std::memory_order_release);
        if (config.install_terminate_handler) {
            impl_->previous_terminate = std::set_terminate(Impl::posix_terminate_handler);
            impl_->terminate_installed = true;
        }
#endif
        impl_->installed = true;
        return true;
    } catch (...) {
        uninstall();
        return false;
    }
}

void BAASCrashReport::uninstall() noexcept
{
    if (!impl_) {
        return;
    }

    if (impl_->installed) {
        if (impl_->terminate_installed) {
            std::set_terminate(impl_->previous_terminate);
            impl_->previous_terminate = nullptr;
            impl_->terminate_installed = false;
        }

#ifdef _WIN32
        SetUnhandledExceptionFilter(impl_->previous_filter);
        impl_->previous_filter = nullptr;
#else
        for (std::size_t i = 0; i < kPosixFatalSignals.size(); ++i) {
            (void)sigaction(kPosixFatalSignals[i], &impl_->previous_actions[i], nullptr);
        }
#endif

        Impl* expected = impl_.get();
        (void)Impl::active_instance.compare_exchange_strong(
                expected,
                nullptr,
                std::memory_order_acq_rel
        );
        impl_->installed = false;
    }

#ifdef _WIN32
    if (impl_->stop_event) {
        SetEvent(impl_->stop_event.get());
    }
    if (impl_->worker.joinable()) {
        impl_->worker.join();
    }
    impl_->request_event.reset();
    impl_->stop_event.reset();
    impl_->finished_event.reset();
    impl_->library.reset();
#endif
}

bool BAASCrashReport::is_installed() const noexcept
{
    return impl_ && impl_->installed;
}

std::filesystem::path BAASCrashReport::dump_path() const
{
    return impl_ ? impl_->dump_path : std::filesystem::path{};
}

std::filesystem::path BAASCrashReport::tail_log_path() const
{
    return impl_ ? impl_->tail_log_path : std::filesystem::path{};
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
        const DWORD dir_attrs = GetFileAttributesW(dump_dir.c_str());
        if (dir_attrs == INVALID_FILE_ATTRIBUTES ||
            (dir_attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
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
            if (item_ec || std::filesystem::is_symlink(st) ||
                !std::filesystem::is_regular_file(st)) {
                continue;
            }
            const std::filesystem::path p = entry.path();
            if (p.extension() != ".dmp") {
                continue;
            }
            const auto mtime = std::filesystem::last_write_time(p, item_ec);
            if (item_ec) {
                continue;
            }
            dumps.push_back(DumpEntry{mtime, BAASTextUtil::path_to_utf8(p.filename()), p});
        }

        if (dumps.size() <= max_files) {
            return 0;
        }
        std::sort(
                dumps.begin(),
                dumps.end(),
                [](const DumpEntry& a, const DumpEntry& b) {
                    if (a.mtime != b.mtime) {
                        return a.mtime < b.mtime;
                    }
                    return a.name < b.name;
                }
        );

        std::size_t pruned = 0;
        const std::size_t to_remove = dumps.size() - max_files;
        for (std::size_t i = 0; i < to_remove; ++i) {
            std::error_code rm_ec;
            if (std::filesystem::remove(dumps[i].path, rm_ec) && !rm_ec) {
                ++pruned;
                std::filesystem::path paired_tail = dumps[i].path;
                paired_tail.replace_extension(".tail.jsonl");
                const auto tail_st = std::filesystem::symlink_status(paired_tail, rm_ec);
                if (!rm_ec && std::filesystem::is_regular_file(tail_st) &&
                    !std::filesystem::is_symlink(tail_st)) {
                    (void)std::filesystem::remove(paired_tail, rm_ec);
                }
            }
        }
        return pruned;
    } catch (...) {
        return 0;
    }
}

BAAS_NAMESPACE_END
