#include "host/BAASProcessControl.h"

#include <array>
#include <atomic>
#include <csignal>
#include <cstddef>
#include <cstring>
#include <limits>
#include <mutex>
#include <thread>
#include <utility>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/syscall.h>
#endif
#endif

#include "BAASExceptions.h"
#include "HostOsUtil.h"

BAAS_NAMESPACE_BEGIN

namespace {

constexpr int kSigNone = 0;
constexpr int kSigInt = 1;
constexpr int kSigTerm = 2;
constexpr int kSigConsole = 3;
constexpr std::size_t kMaxSignalSlots = 16U;

std::mutex g_sig_mutex;
int g_sig_ref_count = 0;
std::atomic<std::uint64_t> g_sig_epoch{0};
std::atomic<int> g_sig_kind{kSigNone};

struct SignalSlot {
#ifdef _WIN32
    std::atomic<HANDLE> event{nullptr};
#else
    int read_fd = -1;
    std::atomic<int> write_fd{-1};
#endif
    std::atomic<bool> in_use{false};
};
std::array<SignalSlot, kMaxSignalSlots> g_sig_slots;

std::size_t find_free_slot_locked()
{
    for (std::size_t i = 0; i < kMaxSignalSlots; ++i) {
        if (!g_sig_slots[i].in_use.load(std::memory_order_relaxed)) {
            return i;
        }
    }
    throw RuntimeError("Exceeded maximum concurrent BAASProcessControl signal listeners");
}

#ifdef _WIN32
using CSignalFn = void (*)(int);
CSignalFn g_prev_sigint = SIG_DFL;
CSignalFn g_prev_sigterm = SIG_DFL;

void broadcast_signal(int kind) noexcept
{
    g_sig_kind.store(kind, std::memory_order_release);
    g_sig_epoch.fetch_add(1, std::memory_order_acq_rel);
    for (auto& slot : g_sig_slots) {
        if (slot.in_use.load(std::memory_order_acquire)) {
            if (const HANDLE ev = slot.event.load(std::memory_order_acquire)) {
                SetEvent(ev);
            }
        }
    }
}

void win_signal_handler(int sig) noexcept { broadcast_signal(sig == SIGTERM ? kSigTerm : kSigInt); }
BOOL WINAPI win_console_handler(DWORD) noexcept { broadcast_signal(kSigConsole); return TRUE; }

std::size_t acquire_signal_slot(HANDLE& out_event, std::uint64_t& out_epoch)
{
    std::lock_guard<std::mutex> lock(g_sig_mutex);
    const std::size_t idx = find_free_slot_locked();
    HANDLE ev = g_sig_slots[idx].event.load(std::memory_order_relaxed);
    if (ev == nullptr) {
        ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (ev == nullptr) {
            throw RuntimeError("Failed to create OS signal wakeup event");
        }
        g_sig_slots[idx].event.store(ev, std::memory_order_release);
    }
    ResetEvent(ev);
    out_epoch = g_sig_epoch.load(std::memory_order_acquire);
    g_sig_slots[idx].in_use.store(true, std::memory_order_release);
    if (g_sig_ref_count++ == 0) {
        g_sig_kind.store(kSigNone, std::memory_order_release);
        (void)SetConsoleCtrlHandler(win_console_handler, TRUE);
        const CSignalFn pi = std::signal(SIGINT, win_signal_handler);
        const CSignalFn pt = std::signal(SIGTERM, win_signal_handler);
        g_prev_sigint = (pi == SIG_ERR) ? SIG_DFL : pi;
        g_prev_sigterm = (pt == SIG_ERR) ? SIG_DFL : pt;
    }
    out_event = ev;
    return idx;
}

void release_signal_slot(std::size_t idx) noexcept
{
    if (idx >= kMaxSignalSlots) {
        return;
    }
    std::lock_guard<std::mutex> lock(g_sig_mutex);
    g_sig_slots[idx].in_use.store(false, std::memory_order_release);
    if (g_sig_ref_count > 0 && --g_sig_ref_count == 0) {
        (void)SetConsoleCtrlHandler(win_console_handler, FALSE);
        (void)std::signal(SIGINT, g_prev_sigint);
        (void)std::signal(SIGTERM, g_prev_sigterm);
        g_prev_sigint = SIG_DFL;
        g_prev_sigterm = SIG_DFL;
    }
}
#else
struct sigaction g_prev_sigint{};
struct sigaction g_prev_sigterm{};

void posix_signal_handler(int sig) noexcept
{
    g_sig_kind.store(sig == SIGTERM ? kSigTerm : kSigInt, std::memory_order_release);
    g_sig_epoch.fetch_add(1, std::memory_order_acq_rel);
    const char b = 1;
    for (auto& slot : g_sig_slots) {
        if (slot.in_use.load(std::memory_order_acquire)) {
            const int wfd = slot.write_fd.load(std::memory_order_acquire);
            if (wfd >= 0) {
                const ssize_t ignored = ::write(wfd, &b, 1);
                (void)ignored;
            }
        }
    }
}

std::size_t acquire_signal_slot(int& out_read_fd, std::uint64_t& out_epoch)
{
    std::lock_guard<std::mutex> lock(g_sig_mutex);
    const std::size_t idx = find_free_slot_locked();
    if (g_sig_slots[idx].read_fd < 0) {
        host_os::ScopedFd rfd;
        host_os::ScopedFd wfd;
        if (!host_os::create_nonblocking_cloexec_pipe(rfd, wfd)) {
            throw RuntimeError("Failed to create OS signal wakeup pipe");
        }
        g_sig_slots[idx].read_fd = rfd.release();
        g_sig_slots[idx].write_fd.store(wfd.release(), std::memory_order_release);
    }
    host_os::drain_posix_pipe(g_sig_slots[idx].read_fd);
    out_epoch = g_sig_epoch.load(std::memory_order_acquire);
    g_sig_slots[idx].in_use.store(true, std::memory_order_release);
    if (g_sig_ref_count++ == 0) {
        g_sig_kind.store(kSigNone, std::memory_order_release);
        struct sigaction act{};
        act.sa_handler = posix_signal_handler;
        sigemptyset(&act.sa_mask);
        (void)sigaction(SIGINT, &act, &g_prev_sigint);
        (void)sigaction(SIGTERM, &act, &g_prev_sigterm);
    }
    out_read_fd = g_sig_slots[idx].read_fd;
    return idx;
}

void release_signal_slot(std::size_t idx) noexcept
{
    if (idx >= kMaxSignalSlots) {
        return;
    }
    std::lock_guard<std::mutex> lock(g_sig_mutex);
    g_sig_slots[idx].in_use.store(false, std::memory_order_release);
    if (g_sig_ref_count > 0 && --g_sig_ref_count == 0) {
        (void)sigaction(SIGINT, &g_prev_sigint, nullptr);
        (void)sigaction(SIGTERM, &g_prev_sigterm, nullptr);
    }
}

bool posix_parent_alive(pid_t parent_pid, bool parent_was_direct_ppid) noexcept
{
    if (parent_pid <= 0) {
        return true;
    }
    if ((parent_was_direct_ppid && ::getppid() != parent_pid) ||
        (::kill(parent_pid, 0) != 0 && errno == ESRCH)) {
        return false;
    }
#ifdef __linux__
    const std::string path = "/proc/" + std::to_string(static_cast<long long>(parent_pid)) + "/stat";
    const host_os::ScopedFd fd(::open(path.c_str(), O_RDONLY | O_CLOEXEC));
    if (!fd.valid()) {
        return errno != ENOENT;
    }
    std::array<char, 512> buf{};
    const ssize_t n = ::read(fd.get(), buf.data(), buf.size() - 1U);
    if (n > 0) {
        buf[static_cast<std::size_t>(n)] = '\0';
        const char* rp = std::strrchr(buf.data(), ')');
        if (rp != nullptr && rp[1] == ' ' && (rp[2] == 'Z' || rp[2] == 'X' || rp[2] == 'x')) {
            return false;
        }
    }
#endif
    return true;
}
#endif

std::string signal_reason_from_kind(int kind)
{
    switch (kind) {
        case kSigInt: return "signal_sigint";
        case kSigTerm: return "signal_sigterm";
        case kSigConsole: return "console_ctrl";
        default: return "os_signal";
    }
}

} // namespace

struct BAASProcessControl::Impl {
    std::mutex lifecycle_mutex;
    bool active = false;

    mutable std::mutex mutex;
    std::shared_ptr<BAASBattleControlToken> control_token;
    std::function<void(const std::string&)> on_stop;
    std::atomic<bool> stopping{false};
    std::string stop_reason;
    std::size_t signal_slot = kMaxSignalSlots;
    std::uint64_t start_signal_epoch = 0;
    std::thread watchdog_thread;

#ifdef _WIN32
    host_os::ScopedHandle parent_handle;
    host_os::ScopedHandle wake_event;
    HANDLE signal_event = nullptr;
#else
    pid_t parent_pid = 0;
    bool parent_was_direct_ppid = false;
    host_os::ScopedFd parent_pidfd;
    host_os::ScopedFd wake_read_fd;
    host_os::ScopedFd wake_write_fd;
    int signal_read_fd = -1;
#endif

    static thread_local Impl* tls_current_watchdog;

    void signal_wake() noexcept
    {
        std::lock_guard<std::mutex> lock(mutex);
#ifdef _WIN32
        if (wake_event) {
            SetEvent(wake_event.get());
        }
#else
        host_os::notify_posix_pipe(wake_write_fd.get());
#endif
    }

    void trigger_stop(const std::string& reason) noexcept
    {
        bool first = false;
        std::string normalized;
        std::shared_ptr<BAASBattleControlToken> token;
        std::function<void(const std::string&)> cb;
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (!stopping.load(std::memory_order_relaxed)) {
                normalized = reason.empty() ? std::string("stopped") : reason;
                stop_reason = normalized;
                stopping.store(true, std::memory_order_release);
                first = true;
                token = control_token;
                cb = on_stop;
            }
        }
        if (!first) {
            return;
        }
        if (token) {
            try {
                token->request_cancel(normalized);
            } catch (...) {
            }
        }
        if (cb) {
            try {
                cb(normalized);
            } catch (...) {
            }
        }
    }

    void close_os_handles() noexcept
    {
        {
            std::lock_guard<std::mutex> lock(mutex);
#ifdef _WIN32
            wake_event.reset();
#else
            wake_write_fd.reset();
#endif
        }
#ifdef _WIN32
        parent_handle.reset();
        signal_event = nullptr;
#else
        parent_pidfd.reset();
        wake_read_fd.reset();
        parent_pid = 0;
        parent_was_direct_ppid = false;
        signal_read_fd = -1;
#endif
        if (signal_slot < kMaxSignalSlots) {
            release_signal_slot(signal_slot);
            signal_slot = kMaxSignalSlots;
        }
    }

    void stop_locked() noexcept
    {
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (!stopping.load(std::memory_order_relaxed)) {
                stop_reason = "host_stop";
                stopping.store(true, std::memory_order_release);
            }
        }
        signal_wake();
        if (watchdog_thread.joinable()) {
            watchdog_thread.join();
        }
        close_os_handles();
        active = false;
    }

    void watchdog_loop()
    {
        struct Scope {
            Impl* prev = tls_current_watchdog;
            explicit Scope(Impl* self) noexcept { tls_current_watchdog = self; }
            ~Scope() noexcept { tls_current_watchdog = prev; }
        };
        const Scope scope(this);

#ifdef _WIN32
        std::array<HANDLE, 3> handles{};
        std::array<int, 3> tags{};
        DWORD count = 0;
        handles[count] = wake_event.get();
        tags[count++] = 0;
        if (parent_handle) {
            handles[count] = parent_handle.get();
            tags[count++] = 1;
        }
        if (signal_event != nullptr) {
            handles[count] = signal_event;
            tags[count++] = 2;
        }
        for (;;) {
            if (stopping.load(std::memory_order_acquire)) {
                return;
            }
            const DWORD waited = WaitForMultipleObjects(count, handles.data(), FALSE, INFINITE);
            if (waited < WAIT_OBJECT_0 || waited >= WAIT_OBJECT_0 + count) {
                return;
            }
            const int tag = tags[static_cast<std::size_t>(waited - WAIT_OBJECT_0)];
            if (tag == 0) {
                return;
            }
            if (tag == 1) {
                trigger_stop("parent_exited");
                return;
            }
            if (tag == 2) {
                // Reset BEFORE checking g_sig_epoch so a fresh signal arriving concurrently is
                // either observed by the load below or re-sets the event for the next wait.
                (void)ResetEvent(signal_event);
                if (g_sig_epoch.load(std::memory_order_acquire) != start_signal_epoch) {
                    trigger_stop(signal_reason_from_kind(g_sig_kind.load(std::memory_order_acquire)));
                    return;
                }
            }
        }
#else
        for (;;) {
            if (parent_pid > 0 && !parent_pidfd.valid() &&
                !posix_parent_alive(parent_pid, parent_was_direct_ppid)) {
                trigger_stop("parent_exited");
                return;
            }
            std::array<pollfd, 3> fds{};
            std::array<int, 3> tags{};
            nfds_t count = 0;
            fds[count] = pollfd{wake_read_fd.get(), POLLIN, 0};
            tags[count++] = 0;
            if (parent_pidfd.valid()) {
                fds[count] = pollfd{parent_pidfd.get(), POLLIN, 0};
                tags[count++] = 1;
            }
            if (signal_read_fd >= 0) {
                fds[count] = pollfd{signal_read_fd, POLLIN, 0};
                tags[count++] = 2;
            }
            const int timeout_ms = (parent_pid > 0 && !parent_pidfd.valid()) ? 50 : -1;
            const int ready = ::poll(fds.data(), count, timeout_ms);
            if (ready < 0) {
                if (errno == EINTR) {
                    continue;
                }
                return;
            }
            for (nfds_t i = 0; ready > 0 && i < count; ++i) {
                if (fds[i].revents == 0) {
                    continue;
                }
                if (tags[i] == 0 && (fds[i].revents & (POLLIN | POLLERR | POLLHUP))) {
                    return;
                }
                if (tags[i] == 1 && (fds[i].revents & (POLLIN | POLLERR | POLLHUP))) {
                    trigger_stop("parent_exited");
                    return;
                }
                if (tags[i] == 2 && (fds[i].revents & POLLIN)) {
                    host_os::drain_posix_pipe(signal_read_fd);
                    if (g_sig_epoch.load(std::memory_order_acquire) != start_signal_epoch) {
                        trigger_stop(signal_reason_from_kind(g_sig_kind.load(std::memory_order_acquire)));
                        return;
                    }
                }
            }
        }
#endif
    }
};

thread_local BAASProcessControl::Impl* BAASProcessControl::Impl::tls_current_watchdog = nullptr;

BAASProcessControl::BAASProcessControl() : impl_(std::make_unique<Impl>()) {}
BAASProcessControl::BAASProcessControl(const BAASProcessControlConfig& config)
    : impl_(std::make_unique<Impl>())
{
    start(config);
}
BAASProcessControl::~BAASProcessControl() noexcept { stop(); }

void BAASProcessControl::start(const BAASProcessControlConfig& config)
{
#ifdef _WIN32
    constexpr auto kMaxPid = static_cast<std::int64_t>((std::numeric_limits<DWORD>::max)());
#else
    constexpr auto kMaxPid = static_cast<std::int64_t>((std::numeric_limits<pid_t>::max)());
#endif
    if (config.parent_pid < 0 || config.parent_pid > kMaxPid) {
        throw ValueError("parent_pid out of platform PID range");
    }

    std::lock_guard<std::mutex> life_lock(impl_->lifecycle_mutex);
    if (impl_->active) {
        impl_->stop_locked();
    }
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->control_token = config.control_token;
        impl_->on_stop = config.on_stop;
        impl_->stopping.store(false, std::memory_order_release);
        impl_->stop_reason.clear();
    }

    try {
#ifdef _WIN32
        if (config.parent_pid > 0) {
            impl_->parent_handle = host_os::adopt_win_handle(
                    OpenProcess(SYNCHRONIZE, FALSE, static_cast<DWORD>(config.parent_pid)));
            if (!impl_->parent_handle || WaitForSingleObject(impl_->parent_handle.get(), 0) != WAIT_TIMEOUT) {
                throw RuntimeError("Parent process unavailable");
            }
        }
        {
            std::lock_guard<std::mutex> lock(impl_->mutex);
            impl_->wake_event = host_os::adopt_win_handle(CreateEventW(nullptr, TRUE, FALSE, nullptr));
            if (!impl_->wake_event) {
                throw RuntimeError("Failed to create process control wakeup event");
            }
        }
        if (config.handle_os_signals) {
            impl_->signal_slot = acquire_signal_slot(impl_->signal_event, impl_->start_signal_epoch);
        }
#else
        impl_->parent_pid = static_cast<pid_t>(config.parent_pid);
        impl_->parent_was_direct_ppid = (impl_->parent_pid > 0 && ::getppid() == impl_->parent_pid);
        if (impl_->parent_pid > 0) {
            if (!posix_parent_alive(impl_->parent_pid, impl_->parent_was_direct_ppid)) {
                throw RuntimeError("Parent process unavailable");
            }
#if defined(__linux__) && defined(SYS_pidfd_open)
            const long raw_pidfd = ::syscall(SYS_pidfd_open, impl_->parent_pid, 0U);
            if (raw_pidfd >= 0) {
                impl_->parent_pidfd.reset(static_cast<int>(raw_pidfd));
            }
#endif
        }
        {
            host_os::ScopedFd rfd;
            host_os::ScopedFd wfd;
            if (!host_os::create_nonblocking_cloexec_pipe(rfd, wfd)) {
                throw RuntimeError("Failed to create process control wakeup pipe");
            }
            impl_->wake_read_fd = std::move(rfd);
            std::lock_guard<std::mutex> lock(impl_->mutex);
            impl_->wake_write_fd = std::move(wfd);
        }
        if (config.handle_os_signals) {
            impl_->signal_slot = acquire_signal_slot(impl_->signal_read_fd, impl_->start_signal_epoch);
        }
#endif
        if (config.parent_pid > 0 || config.handle_os_signals) {
            Impl* raw = impl_.get();
            impl_->watchdog_thread = std::thread([raw]() { raw->watchdog_loop(); });
        }
        impl_->active = true;
    } catch (...) {
        impl_->close_os_handles();
        throw;
    }
}

void BAASProcessControl::stop() noexcept
{
    if (!impl_) {
        return;
    }
    if (Impl::tls_current_watchdog == impl_.get()) {
        {
            std::lock_guard<std::mutex> lock(impl_->mutex);
            if (!impl_->stopping.load(std::memory_order_relaxed)) {
                impl_->stop_reason = "host_stop";
                impl_->stopping.store(true, std::memory_order_release);
            }
        }
        impl_->signal_wake();
        return;
    }
    std::lock_guard<std::mutex> life_lock(impl_->lifecycle_mutex);
    impl_->stop_locked();
}

void BAASProcessControl::request_stop(const std::string& reason) noexcept
{
    if (impl_) {
        impl_->trigger_stop(reason);
        impl_->signal_wake();
    }
}

bool BAASProcessControl::is_stopping() const noexcept
{
    return impl_ && impl_->stopping.load(std::memory_order_acquire);
}

std::string BAASProcessControl::stop_reason() const
{
    if (!impl_) {
        return {};
    }
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->stop_reason;
}

std::int64_t BAASProcessControl::current_pid() noexcept { return host_os::current_process_id(); }

BAAS_NAMESPACE_END
