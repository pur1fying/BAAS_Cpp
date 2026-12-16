#include "cli/CrashReport.h"

#include <array>

#ifdef _WIN32
#include <atomic>
#include <cstddef>
#include <filesystem>
#include <memory>
#include <stop_token>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include <windows.h>
#include <aclapi.h>
#include <dbghelp.h>

#include "cli/RuntimeInstanceLock.h"
#else
#include <fcntl.h>
#include <signal.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

BAAS_NAMESPACE_BEGIN

namespace {

#ifdef _WIN32
using Handle = std::unique_ptr<void, decltype(&CloseHandle)>;
using LocalMemory = std::unique_ptr<std::remove_pointer_t<HLOCAL>, decltype(&LocalFree)>;
using Module = std::unique_ptr<std::remove_pointer_t<HMODULE>, decltype(&FreeLibrary)>;

// Use the actual token user, including for services and elevated processes.
struct DumpSecurity {
    alignas(TOKEN_USER) std::array<std::byte, sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE> user{};
    alignas(ACL) std::array<std::byte, sizeof(ACL) + sizeof(ACCESS_ALLOWED_ACE) + SECURITY_MAX_SID_SIZE> acl{};
    SECURITY_DESCRIPTOR descriptor{};
    SECURITY_ATTRIBUTES attributes{sizeof(SECURITY_ATTRIBUTES), &descriptor, FALSE};

    bool initialize()
    {
        HANDLE raw_token = nullptr;
        if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &raw_token)) {
            return false;
        }
        const Handle token(raw_token, CloseHandle);
        DWORD size = 0;
        if (!GetTokenInformation(token.get(), TokenUser, user.data(), static_cast<DWORD>(user.size()), &size)) {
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

    bool is_private(const Handle& handle) const
    {
        PSID owner = nullptr;
        PACL permissions = nullptr;
        PSECURITY_DESCRIPTOR raw = nullptr;
        if (GetSecurityInfo(handle.get(), SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION,
                            &owner, nullptr, &permissions, nullptr, &raw) != ERROR_SUCCESS) {
            return false;
        }
        const LocalMemory security(static_cast<HLOCAL>(raw), LocalFree);
        SECURITY_DESCRIPTOR_CONTROL control{};
        DWORD revision = 0;
        LPVOID entry = nullptr;
        const auto sid = reinterpret_cast<const TOKEN_USER*>(user.data())->User.Sid;
        if (!GetSecurityDescriptorControl(raw, &control, &revision) || !(control & SE_DACL_PROTECTED) ||
            !owner || !EqualSid(owner, sid) || !permissions || permissions->AceCount != 1 ||
            !GetAce(permissions, 0, &entry)) {
            return false;
        }
        const auto ace = static_cast<ACCESS_ALLOWED_ACE*>(entry);
        return ace->Header.AceType == ACCESS_ALLOWED_ACE_TYPE && ace->Header.AceFlags == 0 &&
               ace->Mask == FILE_ALL_ACCESS && EqualSid(&ace->SidStart, sid);
    }
};

// Pin each directory until the dump is closed. Never follow a junction or
// modify the ACL of an existing directory we do not control.
bool pin_dump_directory(
        const std::filesystem::path& directory,
        DumpSecurity& security,
        std::vector<Handle>& pinned
)
{
    auto path = directory.root_path();
    if (path.native().size() != 3 || path.native()[1] != L':' || GetDriveTypeW(path.c_str()) != DRIVE_FIXED) {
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
            !CreateDirectoryW(path.c_str(), &security.attributes) && GetLastError() != ERROR_ALREADY_EXISTS) {
            return false;
        }
        const auto access = FILE_READ_ATTRIBUTES | (path == directory ? READ_CONTROL : 0);
        const auto handle = CreateFileW(path.c_str(), access, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                        FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (handle == INVALID_HANDLE_VALUE) {
            return false;
        }
        Handle guard(handle, CloseHandle);
        BY_HANDLE_FILE_INFORMATION info{};
        if (!GetFileInformationByHandle(handle, &info) || !(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ||
            (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
            return false;
        }
        pinned.push_back(std::move(guard));
    }
    return !pinned.empty() && security.is_private(pinned.back());
}

struct CrashReporter {
    std::filesystem::path dump_path;
    Module library{nullptr, FreeLibrary};
    Handle request{nullptr, CloseHandle};
    Handle finished{nullptr, CloseHandle};
    MINIDUMP_EXCEPTION_INFORMATION fault{};
    std::atomic_flag reporting{};
    LPTOP_LEVEL_EXCEPTION_FILTER previous_filter = nullptr;
    std::jthread worker;

    ~CrashReporter()
    {
        if (worker.joinable()) {
            SetUnhandledExceptionFilter(previous_filter);
            worker.request_stop();
            SetEvent(request.get());
        }
    }
};

CrashReporter reporter;

void save_dump(decltype(MiniDumpWriteDump)& write_dump)
{
    DumpSecurity security;
    std::vector<Handle> pinned;
    if (!security.initialize() || !pin_dump_directory(reporter.dump_path.parent_path(), security, pinned)) {
        return;
    }
    const auto file = CreateFileW(reporter.dump_path.c_str(), GENERIC_WRITE | READ_CONTROL | DELETE, 0,
                                  &security.attributes, CREATE_NEW, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return;
    }
    const Handle guard(file, CloseHandle);
    FILE_DISPOSITION_INFO disposition{TRUE};
    if (!SetFileInformationByHandle(file, FileDispositionInfo, &disposition, sizeof(disposition)) ||
        !security.is_private(guard)) {
        return;
    }

    // Keep only a filtered local minidump. Raw dumps are never diagnostic exports.
    constexpr auto type = static_cast<MINIDUMP_TYPE>(
            MiniDumpFilterMemory | MiniDumpFilterModulePaths | MiniDumpWithoutOptionalData);
    if (write_dump(GetCurrentProcess(), GetCurrentProcessId(), file, type, &reporter.fault, nullptr, nullptr)) {
        disposition.DeleteFile = FALSE;
        SetFileInformationByHandle(file, FileDispositionInfo, &disposition, sizeof(disposition));
    }
}

LONG WINAPI report_exception(EXCEPTION_POINTERS* error) noexcept
{
    // Do not allocate, load libraries or wait indefinitely on a faulting thread.
    if (!reporter.reporting.test_and_set()) {
        reporter.fault = {GetCurrentThreadId(), error, FALSE};
        if (SetEvent(reporter.request.get())) {
            WaitForSingleObject(reporter.finished.get(), 2000);
        }
    }
    return EXCEPTION_EXECUTE_HANDLER;
}

void prepare_dump()
{
    if (reporter.worker.joinable()) {
        return;
    }
    reporter.dump_path = private_runtime_root() / "crash" /
                         (std::to_string(GetCurrentProcessId()) + "-" + std::to_string(GetTickCount64()) + ".dmp");
    std::array<wchar_t, MAX_PATH> system{};
    const auto length = GetSystemDirectoryW(system.data(), MAX_PATH);
    if (!length || length >= system.size()) {
        return;
    }
    const auto library_path = std::filesystem::path(system.data()) / L"dbghelp.dll";
    reporter.library.reset(LoadLibraryExW(library_path.c_str(), nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32));
    if (!reporter.library) {
        return;
    }
    const auto write_dump = reinterpret_cast<decltype(&MiniDumpWriteDump)>(
            GetProcAddress(reporter.library.get(), "MiniDumpWriteDump"));
    reporter.request.reset(CreateEventW(nullptr, FALSE, FALSE, nullptr));
    reporter.finished.reset(CreateEventW(nullptr, FALSE, FALSE, nullptr));
    if (!write_dump || !reporter.request || !reporter.finished) {
        return;
    }
    reporter.worker = std::jthread([write_dump](std::stop_token stop) {
        if (WaitForSingleObject(reporter.request.get(), INFINITE) != WAIT_OBJECT_0 || stop.stop_requested()) {
            return;
        }
        try {
            save_dump(*write_dump);
        } catch (...) {
            // Diagnostics must not replace the original failure.
        }
        SetEvent(reporter.finished.get());
    });
    reporter.previous_filter = SetUnhandledExceptionFilter(report_exception);
}
#else
void report_signal(int signal) noexcept
{
    // Only attempt a short, atomic notification on a pipe. Never log addresses.
    auto data = std::to_array("BAAS_APP fatal signal 00\n");
    data[data.size() - 4] = static_cast<char>('0' + signal / 10);
    data[data.size() - 3] = static_cast<char>('0' + signal % 10);
    struct stat status{};
    if (fstat(STDERR_FILENO, &status) == 0 && S_ISFIFO(status.st_mode)) {
        const int flags = fcntl(STDERR_FILENO, F_GETFL);
        if (flags >= 0 && fcntl(STDERR_FILENO, F_SETFL, flags | O_NONBLOCK) == 0) {
            const auto ignored = write(STDERR_FILENO, data.data(), data.size() - 1);
            (void)ignored;
            fcntl(STDERR_FILENO, F_SETFL, flags);
        }
    }
    _exit(128 + signal);
}
#endif

} // namespace

void install_crash_report() noexcept
{
#ifdef _WIN32
    SetErrorMode(GetErrorMode() | SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    try {
        prepare_dump();
    } catch (...) {
        // Unavailable diagnostics must not prevent service startup.
    }
#else
    struct sigaction action{};
    action.sa_handler = report_signal;
    action.sa_flags = SA_RESETHAND;
    sigemptyset(&action.sa_mask);
    sigaddset(&action.sa_mask, SIGPIPE);
    for (const int signal : {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT}) {
        sigaction(signal, &action, nullptr);
    }
#endif
}

BAAS_NAMESPACE_END
