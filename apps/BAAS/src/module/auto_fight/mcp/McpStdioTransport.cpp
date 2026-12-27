#include "McpInternal.h"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <fcntl.h>
#include <io.h>
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>
#endif

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <iostream>
#include <memory>
#include <mutex>
#include <string>

#include "log/BAASModuleLogger.h"

BAAS_NAMESPACE_BEGIN

namespace {

const auto kLog = baas_get_logger("mcp.stdio");

} // namespace

struct McpStdioLineReader::State {
    std::mutex mutex;
    std::condition_variable cv;
    std::atomic<bool> cancelled{false};
    std::atomic<bool> in_blocking_read{false};
    bool active = true;
#ifdef _WIN32
    HANDLE in_handle = INVALID_HANDLE_VALUE;
    HANDLE reader_thread = nullptr;
#else
    int wake_read_fd = -1;
    int wake_write_fd = -1;
#endif
};

McpStdioLineReader::McpStdioLineReader(const std::shared_ptr<BAASBattleControlToken>& token)
    : state_(std::make_shared<State>())
{
#ifdef _WIN32
    state_->in_handle = GetStdHandle(STD_INPUT_HANDLE);
    (void)DuplicateHandle(
            GetCurrentProcess(),
            GetCurrentThread(),
            GetCurrentProcess(),
            &state_->reader_thread,
            0,
            FALSE,
            DUPLICATE_SAME_ACCESS
    );
#else
    int fds[2] = {-1, -1};
    if (::pipe(fds) == 0) {
        (void)::fcntl(fds[0], F_SETFD, FD_CLOEXEC);
        (void)::fcntl(fds[1], F_SETFD, FD_CLOEXEC);
        (void)::fcntl(fds[0], F_SETFL, O_NONBLOCK);
        (void)::fcntl(fds[1], F_SETFL, O_NONBLOCK);
        state_->wake_read_fd = fds[0];
        state_->wake_write_fd = fds[1];
    }
#endif
    if (token) {
        auto st = state_;
        token->on_cancel([st]() {
            st->cancelled.store(true, std::memory_order_seq_cst);
#ifdef _WIN32
            int fast_yields = 0;
            for (;;) {
                if (!st->in_blocking_read.load(std::memory_order_seq_cst)) {
                    return;
                }
                {
                    std::lock_guard<std::mutex> lock(st->mutex);
                    if (!st->active || !st->in_blocking_read.load(std::memory_order_seq_cst)) {
                        return;
                    }
                    if (st->in_handle != nullptr && st->in_handle != INVALID_HANDLE_VALUE) {
                        (void)CancelIoEx(st->in_handle, nullptr);
                    }
                    if (st->reader_thread != nullptr && st->reader_thread != INVALID_HANDLE_VALUE) {
                        (void)CancelSynchronousIo(st->reader_thread);
                    }
                }
                if (fast_yields < 32) {
                    ++fast_yields;
                    SwitchToThread();
                    continue;
                }
                std::unique_lock<std::mutex> lock(st->mutex);
                st->cv.wait_for(
                        lock,
                        std::chrono::milliseconds(1),
                        [&]() {
                            return !st->active ||
                                   !st->in_blocking_read.load(std::memory_order_seq_cst);
                        }
                );
            }
#else
            std::lock_guard<std::mutex> lock(st->mutex);
            if (!st->active) {
                return;
            }
            if (st->wake_write_fd >= 0) {
                const char b = 1;
                const ssize_t ignored = ::write(st->wake_write_fd, &b, 1);
                (void)ignored;
            }
#endif
        });
    }
}

McpStdioLineReader::~McpStdioLineReader() noexcept
{
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        state_->active = false;
#ifdef _WIN32
        if (state_->reader_thread != nullptr && state_->reader_thread != INVALID_HANDLE_VALUE) {
            CloseHandle(state_->reader_thread);
            state_->reader_thread = nullptr;
        }
#else
        if (state_->wake_read_fd >= 0) {
            ::close(state_->wake_read_fd);
            state_->wake_read_fd = -1;
        }
        if (state_->wake_write_fd >= 0) {
            ::close(state_->wake_write_fd);
            state_->wake_write_fd = -1;
        }
#endif
    }
    state_->cv.notify_all();
}

bool McpStdioLineReader::next_line(std::string& line)
{
    constexpr std::size_t kMaxBufferBytes = 32U * 1024U * 1024U;
    std::array<char, 4096> chunk{};
    while (!state_->cancelled.load(std::memory_order_acquire)) {
        const std::size_t nl = buffered_.find('\n');
        if (nl != std::string::npos || eof_) {
            if (buffered_.empty()) {
                return false;
            }
            line = buffered_.substr(0, nl);
            buffered_.erase(0, nl == std::string::npos ? nl : nl + 1U);
            return true;
        }
#ifdef _WIN32
        if (state_->in_handle == nullptr || state_->in_handle == INVALID_HANDLE_VALUE) {
            return false;
        }
        struct ScopedReadGuard {
            State& state;
            explicit ScopedReadGuard(State& s) noexcept : state(s)
            {
                state.in_blocking_read.store(true, std::memory_order_seq_cst);
            }
            ~ScopedReadGuard() noexcept
            {
                state.in_blocking_read.store(false, std::memory_order_seq_cst);
                {
                    std::lock_guard<std::mutex> lock(state.mutex);
                }
                state.cv.notify_all();
            }
        };
        DWORD got = 0;
        bool read_ok = false;
        {
            ScopedReadGuard read_guard(*state_);
            if (state_->cancelled.load(std::memory_order_seq_cst)) {
                return false;
            }
            read_ok = ReadFile(
                    state_->in_handle,
                    chunk.data(),
                    static_cast<DWORD>(chunk.size()),
                    &got,
                    nullptr
            ) != FALSE;
        }
        if (!read_ok) {
            if (state_->cancelled.load(std::memory_order_acquire)) {
                return false;
            }
            eof_ = true;
            continue;
        }
        if (got == 0) {
            eof_ = true;
            continue;
        }
        buffered_.append(chunk.data(), static_cast<std::size_t>(got));
#else
        std::array<pollfd, 2> fds{{
                {STDIN_FILENO, POLLIN, 0},
                {state_->wake_read_fd, POLLIN, 0}
        }};
        const int ready = ::poll(fds.data(), state_->wake_read_fd >= 0 ? 2 : 1, -1);
        if (ready < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        if (state_->cancelled.load(std::memory_order_acquire) ||
            (state_->wake_read_fd >= 0 && (fds[1].revents & (POLLIN | POLLERR | POLLHUP)))) {
            return false;
        }
        if (fds[0].revents & (POLLERR | POLLNVAL)) {
            eof_ = true;
            continue;
        }
        if (fds[0].revents & (POLLIN | POLLHUP)) {
            const ssize_t got = ::read(STDIN_FILENO, chunk.data(), chunk.size());
            if (got < 0) {
                if (errno == EINTR) {
                    continue;
                }
                return false;
            }
            if (got == 0) {
                eof_ = true;
                continue;
            }
            buffered_.append(chunk.data(), static_cast<std::size_t>(got));
        }
#endif
        if (buffered_.size() > kMaxBufferBytes) {
            return false;
        }
    }
    return false;
}

int run_mcp_stdio_transport(
        McpWorkspaceSession& session,
        BAASAppHost& host,
        McpDiagnostics& diagnostics,
        const std::string& workspace_utf8,
        bool legacy,
        bool suppress_diagnostics
)
{
#ifdef _WIN32
    (void)_setmode(_fileno(stdin), _O_BINARY);
    (void)_setmode(_fileno(stdout), _O_BINARY);
#endif
    BAAS_LOG_INFO(kLog, "mcp.started", "transport", "stdio", "workspace", workspace_utf8);
    if (!legacy && !suppress_diagnostics) {
        diagnostics.try_write_json(session.status_json("stdio", ""));
    }
    McpStdioLineReader reader(host.control_token());
    std::string line;
    while (reader.next_line(line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (line.empty()) {
            continue;
        }
        const auto resp = session.handle_jsonrpc_line(line);
        diagnostics.emit_workspace_event(session.take_workspace_event(), suppress_diagnostics);
        if (resp.has_value()) {
            std::cout << *resp << '\n';
            if (!std::cout.flush()) {
                // The peer cannot receive responses. Do not execute buffered mutations.
                return 1;
            }
        }
    }
    BAAS_LOG_INFO(kLog, "mcp.stopped", "transport", "stdio");
    return 0;
}

BAAS_NAMESPACE_END
