#include "host/BAASProcessControl.h"

#include <array>
#include <atomic>
#include <condition_variable>
#include <csignal>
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
#include <signal.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/prctl.h>
#endif
#endif

#include "BAASExceptions.h"

BAAS_NAMESPACE_BEGIN

namespace {

std::mutex g_signal_reg_mutex;
int g_signal_ref_count = 0;
std::atomic<int> g_last_signal_kind{0};

constexpr int kSigKindNone = 0;
constexpr int kSigKindInt = 1;
constexpr int kSigKindTerm = 2;
constexpr int kSigKindConsole = 3;

#ifdef _WIN32
// Process-lifetime wakeup event (never closed while process is alive so an in-flight
// ConsoleCtrlHandler or signal callback can never touch a closed/reused HANDLE).
std::atomic<HANDLE> g_signal_event{nullptr};

void signal_os_event(int kind) noexcept
{
    g_last_signal_kind.store(kind, std::memory_order_release);
    const HANDLE ev = g_signal_event.load(std::memory_order_acquire);
    if (ev != nullptr) {
        SetEvent(ev);
    }
}

void os_signal_handler(int sig) noexcept
{
    signal_os_event(sig == SIGTERM ? kSigKindTerm : kSigKindInt);
}

BOOL WINAPI win32_console_ctrl_handler(DWORD) noexcept
{
    signal_os_event(kSigKindConsole);
    return TRUE;
}

HANDLE acquire_os_signal_event()
{
    std::lock_guard<std::mutex> lock(g_signal_reg_mutex);
    HANDLE ev = g_signal_event.load(std::memory_order_acquire);
    if (ev == nullptr) {
        ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (ev == nullptr) {
            throw RuntimeError("Failed to create OS signal wakeup event");
        }
        g_signal_event.store(ev, std::memory_order_release);
    }
    if (g_signal_ref_count == 0) {
        g_last_signal_kind.store(kSigKindNone, std::memory_order_release);
        ResetEvent(ev);
        (void)SetConsoleCtrlHandler(win32_console_ctrl_handler, TRUE);
        (void)std::signal(SIGINT, os_signal_handler);
        (void)std::signal(SIGTERM, os_signal_handler);
    }
    ++g_signal_ref_count;
    return ev;
}

void release_os_signal_event() noexcept
{
    std::lock_guard<std::mutex> lock(g_signal_reg_mutex);
    if (g_signal_ref_count <= 0) {
        return;
    }
    --g_signal_ref_count;
    if (g_signal_ref_count == 0) {
        (void)SetConsoleCtrlHandler(win32_console_ctrl_handler, FALSE);
        (void)std::signal(SIGINT, SIG_DFL);
        (void)std::signal(SIGTERM, SIG_DFL);
    }
}
#else
// Process-lifetime self-pipe so an in-flight async signal handler never writes to a closed fd.
int g_sig_pipe_read = -1;
std::atomic<int> g_sig_pipe_write{-1};
struct sigaction g_prev_sigint{};
struct sigaction g_prev_sigterm{};

void posix_stop_signal_handler(int sig) noexcept
{
    g_last_signal_kind.store(sig == SIGTERM ? kSigKindTerm : kSigKindInt, std::memory_order_release);
    const int wfd = g_sig_pipe_write.load(std::memory_order_acquire);
    if (wfd >= 0) {
        const char b = 1;
        const ssize_t ignored = ::write(wfd, &b, 1);
        (void)ignored;
    }
}

int acquire_os_signal_pipe()
{
    std::lock_guard<std::mutex> lock(g_signal_reg_mutex);
    if (g_sig_pipe_read < 0) {
        int fds[2] = {-1, -1};
        if (::pipe(fds) != 0) {
            throw RuntimeError("Failed to create OS signal wakeup pipe");
        }
        (void)::fcntl(fds[0], F_SETFD, FD_CLOEXEC);
        (void)::fcntl(fds[1], F_SETFD, FD_CLOEXEC);
        (void)::fcntl(fds[0], F_SETFL, O_NONBLOCK);
        (void)::fcntl(fds[1], F_SETFL, O_NONBLOCK);
        g_sig_pipe_read = fds[0];
        g_sig_pipe_write.store(fds[1], std::memory_order_release);
    }
    if (g_signal_ref_count == 0) {
        g_last_signal_kind.store(kSigKindNone, std::memory_order_release);
        std::array<char, 64> drain{};
        while (::read(g_sig_pipe_read, drain.data(), drain.size()) > 0) {
        }
        struct sigaction act{};
        act.sa_handler = posix_stop_signal_handler;
        sigemptyset(&act.sa_mask);
        act.sa_flags = 0;
        (void)sigaction(SIGINT, &act, &g_prev_sigint);
        (void)sigaction(SIGTERM, &act, &g_prev_sigterm);
    }
    ++g_signal_ref_count;
    return g_sig_pipe_read;
}

void release_os_signal_pipe() noexcept
{
    std::lock_guard<std::mutex> lock(g_signal_reg_mutex);
    if (g_signal_ref_count <= 0) {
        return;
    }
    --g_signal_ref_count;
    if (g_signal_ref_count == 0) {
        (void)sigaction(SIGINT, &g_prev_sigint, nullptr);
        (void)sigaction(SIGTERM, &g_prev_sigterm, nullptr);
    }
}

bool posix_parent_alive(
        pid_t parent_pid,
        bool parent_was_direct_ppid
) noexcept
{
    if (parent_pid <= 0) {
        return true;
    }
    if (parent_was_direct_ppid && ::getppid() != parent_pid) {
        return false;
    }
    if (::kill(parent_pid, 0) != 0 && errno == ESRCH) {
        return false;
    }
    return true;
}
#endif

std::string signal_reason_from_kind(int kind)
{
    switch (kind) {
        case kSigKindInt:
            return "signal_sigint";
        case kSigKindTerm:
            return "signal_sigterm";
        case kSigKindConsole:
            return "console_ctrl";
        default:
            return "os_signal";
    }
}

} // namespace

struct BAASProcessControl::Impl {
    std::mutex lifecycle_mutex;
    std::shared_ptr<BAASBattleControlToken> control_token;
    std::function<void(const std::string&)> on_stop;
    bool os_signals_registered = false;
    bool active = false;

    mutable std::mutex mutex;
    mutable std::condition_variable cv;
    std::atomic<bool> stopping{false};
    std::string stop_reason;

    std::thread watchdog_thread;

#ifdef _WIN32
    HANDLE parent_handle = nullptr;
    HANDLE wake_event = nullptr;
    HANDLE signal_event = nullptr;
#else
    pid_t parent_pid = 0;
    bool parent_was_direct_ppid = false;
    bool pdeathsig_armed = false;
    int wake_read_fd = -1;
    int wake_write_fd = -1;
    int signal_read_fd = -1;
#endif

    static thread_local Impl* tls_current_watchdog;

    void signal_wake() noexcept
    {
#ifdef _WIN32
        if (wake_event != nullptr) {
            SetEvent(wake_event);
        }
#else
        if (wake_write_fd >= 0) {
            const char b = 1;
            const ssize_t ignored = ::write(wake_write_fd, &b, 1);
            (void)ignored;
        }
#endif
    }

    void trigger_stop(const std::string& reason) noexcept
    {
        bool first = false;
        std::shared_ptr<BAASBattleControlToken> token;
        std::function<void(const std::string&)> cb;
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (!stopping.load(std::memory_order_relaxed)) {
                stop_reason = reason.empty() ? std::string("stopped") : reason;
                stopping.store(true, std::memory_order_release);
                first = true;
                token = control_token;
                cb = on_stop;
            }
        }
        cv.notify_all();

        if (first) {
            if (token) {
                try {
                    token->request_cancel(reason);
                } catch (...) {
                }
            }
            if (cb) {
                try {
                    cb(reason);
                } catch (...) {
                }
            }
        }
    }

    void close_os_handles() noexcept
    {
#ifdef _WIN32
        if (parent_handle != nullptr) {
            CloseHandle(parent_handle);
            parent_handle = nullptr;
        }
        if (wake_event != nullptr) {
            CloseHandle(wake_event);
            wake_event = nullptr;
        }
        if (os_signals_registered) {
            release_os_signal_event();
            signal_event = nullptr;
            os_signals_registered = false;
        }
#else
#ifdef __linux__
        if (pdeathsig_armed) {
            (void)::prctl(PR_SET_PDEATHSIG, 0);
            pdeathsig_armed = false;
        }
#endif
        if (wake_read_fd >= 0) {
            ::close(wake_read_fd);
            wake_read_fd = -1;
        }
        if (wake_write_fd >= 0) {
            ::close(wake_write_fd);
            wake_write_fd = -1;
        }
        if (os_signals_registered) {
            release_os_signal_pipe();
            signal_read_fd = -1;
            os_signals_registered = false;
        }
#endif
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
        cv.notify_all();
        signal_wake();

        if (watchdog_thread.joinable()) {
            watchdog_thread.join();
        }
        close_os_handles();
        active = false;
    }

    void watchdog_loop()
    {
        struct ThreadScope {
            Impl* prev = nullptr;
            explicit ThreadScope(Impl* self) noexcept
                : prev(tls_current_watchdog)
            {
                tls_current_watchdog = self;
            }
            ~ThreadScope() noexcept
            {
                tls_current_watchdog = prev;
            }
        };
        const ThreadScope scope(this);

#ifdef _WIN32
        std::array<HANDLE, 3> handles{};
        std::array<int, 3> tags{};
        DWORD count = 0;

        handles[count] = wake_event;
        tags[count] = 0;
        ++count;

        if (parent_handle != nullptr) {
            handles[count] = parent_handle;
            tags[count] = 1;
            ++count;
        }
        if (signal_event != nullptr) {
            handles[count] = signal_event;
            tags[count] = 2;
            ++count;
        }

        const DWORD waited = WaitForMultipleObjects(count, handles.data(), FALSE, INFINITE);
        if (waited >= WAIT_OBJECT_0 && waited < WAIT_OBJECT_0 + count) {
            const int tag = tags[static_cast<std::size_t>(waited - WAIT_OBJECT_0)];
            if (tag == 1) {
                trigger_stop("parent_exited");
            } else if (tag == 2) {
                trigger_stop(signal_reason_from_kind(g_last_signal_kind.load(std::memory_order_acquire)));
            }
        }
#else
        for (;;) {
            if (parent_pid > 0 && !posix_parent_alive(parent_pid, parent_was_direct_ppid)) {
                trigger_stop("parent_exited");
                return;
            }
            std::array<pollfd, 2> fds{};
            nfds_t count = 0;
            fds[count++] = pollfd{wake_read_fd, POLLIN, 0};
            if (signal_read_fd >= 0) {
                fds[count++] = pollfd{signal_read_fd, POLLIN, 0};
            }
            const int timeout_ms = parent_pid > 0 ? 50 : -1;
            const int ready = ::poll(fds.data(), count, timeout_ms);
            if (ready < 0) {
                if (errno == EINTR) {
                    continue;
                }
                return;
            }
            if (ready > 0) {
                if (fds[0].revents & (POLLIN | POLLERR | POLLHUP)) {
                    return;
                }
                if (count > 1 && (fds[1].revents & POLLIN)) {
                    trigger_stop(
                            signal_reason_from_kind(g_last_signal_kind.load(std::memory_order_acquire))
                    );
                    return;
                }
            }
        }
#endif
    }
};

thread_local BAASProcessControl::Impl* BAASProcessControl::Impl::tls_current_watchdog = nullptr;

BAASProcessControl::BAASProcessControl()
    : impl_(std::make_unique<Impl>())
{
}

BAASProcessControl::BAASProcessControl(const BAASProcessControlConfig& config)
    : impl_(std::make_unique<Impl>())
{
    start(config);
}

BAASProcessControl::~BAASProcessControl() noexcept
{
    stop();
}

BAASProcessControl::BAASProcessControl(BAASProcessControl&& other) noexcept
    : impl_(std::move(other.impl_))
{
}

BAASProcessControl& BAASProcessControl::operator=(BAASProcessControl&& other) noexcept
{
    if (this != &other) {
        stop();
        impl_ = std::move(other.impl_);
    }
    return *this;
}

void BAASProcessControl::start(const BAASProcessControlConfig& config)
{
    if (!impl_) {
        impl_ = std::make_unique<Impl>();
    }
    std::lock_guard<std::mutex> life_lock(impl_->lifecycle_mutex);
    if (impl_->active) {
        impl_->stop_locked();
    }

    impl_->control_token = config.control_token;
    impl_->on_stop = config.on_stop;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->stopping.store(false, std::memory_order_release);
        impl_->stop_reason.clear();
    }

    try {
#ifdef _WIN32
        if (config.parent_pid > 0) {
            impl_->parent_handle = OpenProcess(
                    SYNCHRONIZE,
                    FALSE,
                    static_cast<DWORD>(config.parent_pid)
            );
            if (impl_->parent_handle == nullptr ||
                WaitForSingleObject(impl_->parent_handle, 0) != WAIT_TIMEOUT) {
                throw RuntimeError("Parent process unavailable");
            }
        }
        impl_->wake_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (impl_->wake_event == nullptr) {
            throw RuntimeError("Failed to create process control wakeup event");
        }
        if (config.handle_os_signals) {
            impl_->signal_event = acquire_os_signal_event();
            impl_->os_signals_registered = true;
        }
#else
        impl_->parent_pid = static_cast<pid_t>(config.parent_pid);
        impl_->parent_was_direct_ppid =
                (impl_->parent_pid > 0 && ::getppid() == impl_->parent_pid);
        if (impl_->parent_pid > 0) {
            if (!posix_parent_alive(impl_->parent_pid, impl_->parent_was_direct_ppid)) {
                throw RuntimeError("Parent process unavailable");
            }
        }
        int fds[2] = {-1, -1};
        if (::pipe(fds) != 0) {
            throw RuntimeError("Failed to create process control wakeup pipe");
        }
        impl_->wake_read_fd = fds[0];
        impl_->wake_write_fd = fds[1];
        (void)::fcntl(impl_->wake_read_fd, F_SETFD, FD_CLOEXEC);
        (void)::fcntl(impl_->wake_write_fd, F_SETFD, FD_CLOEXEC);
        (void)::fcntl(impl_->wake_read_fd, F_SETFL, O_NONBLOCK);
        (void)::fcntl(impl_->wake_write_fd, F_SETFL, O_NONBLOCK);
        if (config.handle_os_signals) {
            impl_->signal_read_fd = acquire_os_signal_pipe();
            impl_->os_signals_registered = true;
#ifdef __linux__
            // Only arm PR_SET_PDEATHSIG when SIGTERM is actually caught by our handler.
            if (impl_->parent_was_direct_ppid) {
                if (::prctl(PR_SET_PDEATHSIG, SIGTERM) == 0) {
                    impl_->pdeathsig_armed = true;
                }
                if (::getppid() != impl_->parent_pid) {
                    throw RuntimeError("Parent process exited during startup");
                }
            }
#endif
        }
#endif

        if (config.parent_pid > 0 || config.handle_os_signals) {
            Impl* raw_impl = impl_.get();
            impl_->watchdog_thread = std::thread([raw_impl]() { raw_impl->watchdog_loop(); });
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
    // If called re-entrantly from on_stop on watchdog_thread, defer join/close to owner teardown.
    if (Impl::tls_current_watchdog == impl_.get()) {
        {
            std::lock_guard<std::mutex> lock(impl_->mutex);
            if (!impl_->stopping.load(std::memory_order_relaxed)) {
                impl_->stop_reason = "host_stop";
                impl_->stopping.store(true, std::memory_order_release);
            }
        }
        impl_->cv.notify_all();
        impl_->signal_wake();
        return;
    }

    std::lock_guard<std::mutex> life_lock(impl_->lifecycle_mutex);
    impl_->stop_locked();
}

void BAASProcessControl::request_stop(const std::string& reason) noexcept
{
    if (!impl_) {
        return;
    }
    impl_->trigger_stop(reason);
    impl_->signal_wake();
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

void BAASProcessControl::wait_until_stopped() const
{
    if (!impl_) {
        return;
    }
    std::unique_lock<std::mutex> lock(impl_->mutex);
    impl_->cv.wait(lock, [this]() { return impl_->stopping.load(std::memory_order_acquire); });
}

bool BAASProcessControl::wait_until_stopped_for(std::chrono::milliseconds timeout) const
{
    if (!impl_) {
        return true;
    }
    std::unique_lock<std::mutex> lock(impl_->mutex);
    return impl_->cv.wait_for(lock, timeout, [this]() {
        return impl_->stopping.load(std::memory_order_acquire);
    });
}

std::int64_t BAASProcessControl::current_pid() noexcept
{
#ifdef _WIN32
    return static_cast<std::int64_t>(GetCurrentProcessId());
#else
    return static_cast<std::int64_t>(::getpid());
#endif
}

BAAS_NAMESPACE_END
