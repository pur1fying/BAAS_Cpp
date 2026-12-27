#include "HostOsUtil.h"

#include <algorithm>
#include <chrono>

#ifdef _WIN32
#include <bcrypt.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <unistd.h>
#if defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__NetBSD__)
#include <stdlib.h>
#endif
#endif

BAAS_NAMESPACE_BEGIN

namespace host_os {

std::int64_t current_process_id() noexcept
{
#ifdef _WIN32
    return static_cast<std::int64_t>(GetCurrentProcessId());
#else
    return static_cast<std::int64_t>(::getpid());
#endif
}

std::int64_t current_epoch_ms() noexcept
{
    const auto now = std::chrono::system_clock::now().time_since_epoch();
    return std::chrono::duration_cast<std::chrono::milliseconds>(now).count();
}

bool read_random_bytes(unsigned char* out, std::size_t len) noexcept
{
    if (out == nullptr || len == 0) {
        return false;
    }
#ifdef _WIN32
    return BCryptGenRandom(nullptr, out, static_cast<ULONG>(len), BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0;
#elif defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__NetBSD__)
    ::arc4random_buf(out, len);
    return true;
#else
    const ScopedFd fd(::open("/dev/urandom", O_RDONLY | O_CLOEXEC));
    if (!fd.valid()) {
        return false;
    }
    std::size_t offset = 0;
    while (offset < len) {
        const ssize_t n = ::read(fd.get(), out + offset, len - offset);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        if (n == 0) {
            return false;
        }
        offset += static_cast<std::size_t>(n);
    }
    return true;
#endif
}

#ifdef _WIN32
ScopedHandle duplicate_non_inheritable(HANDLE src) noexcept
{
    if (!is_valid_win_handle(src)) {
        return ScopedHandle(nullptr);
    }
    HANDLE dup_h = nullptr;
    if (!DuplicateHandle(GetCurrentProcess(), src, GetCurrentProcess(), &dup_h,
                         0, FALSE, DUPLICATE_SAME_ACCESS)) {
        return ScopedHandle(nullptr);
    }
    return adopt_win_handle(dup_h);
}

bool is_reparse_point_win(const wchar_t* path) noexcept
{
    if (path == nullptr || *path == L'\0') {
        return false;
    }
    const DWORD attrs = GetFileAttributesW(path);
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
}

bool write_all_win_handle(HANDLE h, const void* data, std::size_t size) noexcept
{
    if (!is_valid_win_handle(h)) {
        return false;
    }
    const auto* bytes = static_cast<const char*>(data);
    std::size_t offset = 0;
    while (offset < size) {
        const DWORD chunk = static_cast<DWORD>(std::min<std::size_t>(size - offset, 65536U));
        DWORD written = 0;
        if (!WriteFile(h, bytes + offset, chunk, &written, nullptr) || written == 0) {
            return false;
        }
        offset += static_cast<std::size_t>(written);
    }
    return true;
}

bool OwnerOnlySecurity::initialize() noexcept
{
    HANDLE raw_token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &raw_token)) {
        return false;
    }
    const ScopedHandle token = adopt_win_handle(raw_token);
    DWORD size = 0;
    if (!GetTokenInformation(token.get(), TokenUser, user.data(),
                             static_cast<DWORD>(user.size()), &size)) {
        return false;
    }
    const auto sid = reinterpret_cast<const TOKEN_USER*>(user.data())->User.Sid;
    const auto dacl = reinterpret_cast<PACL>(acl.data());
    return InitializeAcl(dacl, static_cast<DWORD>(acl.size()), ACL_REVISION) &&
           AddAccessAllowedAce(dacl, ACL_REVISION, FILE_ALL_ACCESS, sid) &&
           InitializeSecurityDescriptor(&descriptor, SECURITY_DESCRIPTOR_REVISION) &&
           SetSecurityDescriptorOwner(&descriptor, sid, FALSE) &&
           SetSecurityDescriptorDacl(&descriptor, TRUE, dacl, FALSE) &&
           SetSecurityDescriptorControl(&descriptor, SE_DACL_PROTECTED, SE_DACL_PROTECTED);
}

bool OwnerOnlySecurity::is_private(HANDLE handle) const noexcept
{
    if (!is_valid_win_handle(handle)) {
        return false;
    }
    alignas(SECURITY_DESCRIPTOR) std::array<std::byte, 4096> sd_buf{};
    DWORD needed = 0;
    if (!GetKernelObjectSecurity(handle, OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION,
                                 sd_buf.data(), static_cast<DWORD>(sd_buf.size()), &needed)) {
        return false;
    }
    auto* raw_sd = reinterpret_cast<PSECURITY_DESCRIPTOR>(sd_buf.data());
    SECURITY_DESCRIPTOR_CONTROL control{};
    DWORD revision = 0;
    PSID owner = nullptr;
    BOOL owner_def = FALSE;
    BOOL dacl_present = FALSE;
    PACL permissions = nullptr;
    BOOL dacl_def = FALSE;
    LPVOID entry = nullptr;
    const auto sid = reinterpret_cast<const TOKEN_USER*>(user.data())->User.Sid;
    if (!GetSecurityDescriptorControl(raw_sd, &control, &revision) ||
        !(control & SE_DACL_PROTECTED) ||
        !GetSecurityDescriptorOwner(raw_sd, &owner, &owner_def) || !owner || !EqualSid(owner, sid) ||
        !GetSecurityDescriptorDacl(raw_sd, &dacl_present, &permissions, &dacl_def) ||
        !dacl_present || !permissions || permissions->AceCount != 1 ||
        !GetAce(permissions, 0, &entry)) {
        return false;
    }
    const auto* ace = static_cast<const ACCESS_ALLOWED_ACE*>(entry);
    return ace->Header.AceType == ACCESS_ALLOWED_ACE_TYPE && ace->Header.AceFlags == 0 &&
           ace->Mask == FILE_ALL_ACCESS && EqualSid(const_cast<DWORD*>(&ace->SidStart), sid);
}
#else
void ScopedFd::reset(int next_fd) noexcept
{
    if (fd_ >= 0) {
        ::close(fd_);
    }
    fd_ = next_fd;
}

bool create_nonblocking_cloexec_pipe(ScopedFd& read_fd, ScopedFd& write_fd) noexcept
{
    int fds[2] = {-1, -1};
#if defined(__linux__) || defined(__ANDROID__) || defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__NetBSD__)
    if (::pipe2(fds, O_CLOEXEC | O_NONBLOCK) != 0) {
        return false;
    }
#else
    if (::pipe(fds) != 0) {
        return false;
    }
    (void)::fcntl(fds[0], F_SETFD, FD_CLOEXEC);
    (void)::fcntl(fds[1], F_SETFD, FD_CLOEXEC);
    (void)::fcntl(fds[0], F_SETFL, O_NONBLOCK);
    (void)::fcntl(fds[1], F_SETFL, O_NONBLOCK);
#endif
    read_fd.reset(fds[0]);
    write_fd.reset(fds[1]);
    return true;
}

void notify_posix_pipe(int write_fd) noexcept
{
    if (write_fd >= 0) {
        const char byte = 1;
        const ssize_t ignored = ::write(write_fd, &byte, 1);
        (void)ignored;
    }
}

void drain_posix_pipe(int read_fd) noexcept
{
    if (read_fd < 0) {
        return;
    }
    std::array<char, 64> drain{};
    while (::read(read_fd, drain.data(), drain.size()) > 0) {
    }
}

bool write_all_fd(int fd, const void* data, std::size_t size) noexcept
{
    if (fd < 0) {
        return false;
    }
    const auto* bytes = static_cast<const char*>(data);
    std::size_t offset = 0;
    while (offset < size) {
        const ssize_t n = ::write(fd, bytes + offset, size - offset);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        if (n == 0) {
            return false;
        }
        offset += static_cast<std::size_t>(n);
    }
    return true;
}
#endif

} // namespace host_os

BAAS_NAMESPACE_END
