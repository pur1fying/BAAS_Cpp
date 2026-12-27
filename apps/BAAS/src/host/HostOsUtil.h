#ifndef BAAS_CPP_HOST_HOSTOSUTIL_H_
#define BAAS_CPP_HOST_HOSTOSUTIL_H_

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <type_traits>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include "core_defines.h"

BAAS_NAMESPACE_BEGIN

namespace host_os {

[[nodiscard]] std::int64_t current_process_id() noexcept;
[[nodiscard]] std::int64_t current_epoch_ms() noexcept;
[[nodiscard]] bool read_random_bytes(unsigned char* out, std::size_t len) noexcept;

#ifdef _WIN32
[[nodiscard]] inline bool is_valid_win_handle(HANDLE h) noexcept
{
    return h != nullptr && h != INVALID_HANDLE_VALUE;
}

struct WinHandleDeleter {
    void operator()(HANDLE h) const noexcept
    {
        if (is_valid_win_handle(h)) {
            CloseHandle(h);
        }
    }
};

using ScopedHandle = std::unique_ptr<void, WinHandleDeleter>;

[[nodiscard]] inline ScopedHandle adopt_win_handle(HANDLE h) noexcept
{
    return ScopedHandle(is_valid_win_handle(h) ? h : nullptr);
}

[[nodiscard]] ScopedHandle duplicate_non_inheritable(HANDLE src) noexcept;
[[nodiscard]] bool is_reparse_point_win(const wchar_t* path) noexcept;
[[nodiscard]] bool write_all_win_handle(HANDLE h, const void* data, std::size_t size) noexcept;

// Owner-only protected NTFS security descriptor (zero heap allocations in is_private).
struct OwnerOnlySecurity {
    alignas(TOKEN_USER) std::array<std::byte, sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE> user{};
    alignas(ACL) std::array<std::byte, sizeof(ACL) + sizeof(ACCESS_ALLOWED_ACE) + SECURITY_MAX_SID_SIZE> acl{};
    SECURITY_DESCRIPTOR descriptor{};
    SECURITY_ATTRIBUTES attributes{sizeof(SECURITY_ATTRIBUTES), &descriptor, FALSE};

    [[nodiscard]] bool initialize() noexcept;
    [[nodiscard]] bool is_private(HANDLE handle) const noexcept;
};
#else
class ScopedFd {
public:
    ScopedFd() noexcept = default;
    explicit ScopedFd(int fd) noexcept : fd_(fd) {}
    ~ScopedFd() noexcept { reset(); }

    ScopedFd(const ScopedFd&) = delete;
    ScopedFd& operator=(const ScopedFd&) = delete;
    ScopedFd(ScopedFd&& other) noexcept : fd_(other.release()) {}
    ScopedFd& operator=(ScopedFd&& other) noexcept
    {
        if (this != &other) {
            reset(other.release());
        }
        return *this;
    }

    [[nodiscard]] int get() const noexcept { return fd_; }
    [[nodiscard]] bool valid() const noexcept { return fd_ >= 0; }
    [[nodiscard]] int release() noexcept
    {
        const int prev = fd_;
        fd_ = -1;
        return prev;
    }
    void reset(int next_fd = -1) noexcept;

private:
    int fd_ = -1;
};

[[nodiscard]] bool create_nonblocking_cloexec_pipe(ScopedFd& read_fd, ScopedFd& write_fd) noexcept;
void notify_posix_pipe(int write_fd) noexcept;
void drain_posix_pipe(int read_fd) noexcept;
[[nodiscard]] bool write_all_fd(int fd, const void* data, std::size_t size) noexcept;
#endif

} // namespace host_os

BAAS_NAMESPACE_END

#endif // BAAS_CPP_HOST_HOSTOSUTIL_H_
