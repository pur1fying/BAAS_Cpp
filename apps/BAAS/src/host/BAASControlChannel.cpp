#include "host/BAASControlChannel.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <map>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <io.h>
#include <windows.h>
#else
#include <cerrno>
#include <csignal>
#include <fcntl.h>
#include <poll.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "BAASExceptions.h"
#include "log/BAASLogSystem.h"
#include "log/BAASModuleLogger.h"

BAAS_NAMESPACE_BEGIN

namespace {

const auto kControlLog = baas_get_logger("host.control_channel");

constexpr int kJsonRpcParseError = -32700;
constexpr int kJsonRpcInvalidRequest = -32600;
constexpr int kJsonRpcMethodNotFound = -32601;
constexpr int kJsonRpcInvalidParams = -32602;
constexpr int kJsonRpcInternalError = -32603;

std::int64_t current_epoch_ms() noexcept
{
    const auto now = std::chrono::system_clock::now().time_since_epoch();
    return std::chrono::duration_cast<std::chrono::milliseconds>(now).count();
}

std::int64_t current_process_id() noexcept
{
#ifdef _WIN32
    return static_cast<std::int64_t>(GetCurrentProcessId());
#else
    return static_cast<std::int64_t>(::getpid());
#endif
}

std::string dump_json_safe(const nlohmann::json& value)
{
    return value.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}

std::string trim_ascii_whitespace(std::string_view input)
{
    const std::size_t first = input.find_first_not_of(" \t\r\n");
    if (first == std::string_view::npos) {
        return {};
    }
    const std::size_t last = input.find_last_not_of(" \t\r\n");
    return std::string(input.substr(first, last - first + 1U));
}

struct QueuedFrame {
    std::uint64_t seq = 0;
    std::string wire;
};

#ifdef _WIN32
bool is_valid_win_handle(HANDLE h) noexcept
{
    return h != nullptr && h != INVALID_HANDLE_VALUE;
}

HANDLE duplicate_non_inheritable(HANDLE src)
{
    if (!is_valid_win_handle(src)) {
        return INVALID_HANDLE_VALUE;
    }
    HANDLE dup_h = INVALID_HANDLE_VALUE;
    if (!DuplicateHandle(GetCurrentProcess(), src, GetCurrentProcess(), &dup_h,
                         0, FALSE, DUPLICATE_SAME_ACCESS)) {
        return INVALID_HANDLE_VALUE;
    }
    return dup_h;
}

void cancel_win32_thread_io(
        HANDLE io_handle,
        std::thread& worker,
        std::mutex& state_mutex,
        std::condition_variable& cv,
        bool& exited_flag
) noexcept
{
    const HANDLE native = static_cast<HANDLE>(worker.native_handle());
    for (;;) {
        if (is_valid_win_handle(io_handle)) {
            (void)CancelIoEx(io_handle, nullptr);
        }
        if (is_valid_win_handle(native)) {
            (void)CancelSynchronousIo(native);
        }
        std::unique_lock<std::mutex> lock(state_mutex);
        if (cv.wait_for(lock, std::chrono::milliseconds(1), [&]() { return exited_flag; })) {
            return;
        }
    }
}
#else
bool create_nonblocking_cloexec_pipe(
        int& read_fd_out,
        int& write_fd_out
) noexcept
{
    int fds[2] = {-1, -1};
    if (::pipe(fds) != 0) {
        return false;
    }
    (void)::fcntl(fds[0], F_SETFD, FD_CLOEXEC);
    (void)::fcntl(fds[1], F_SETFD, FD_CLOEXEC);
    (void)::fcntl(fds[0], F_SETFL, O_NONBLOCK);
    (void)::fcntl(fds[1], F_SETFL, O_NONBLOCK);
    read_fd_out = fds[0];
    write_fd_out = fds[1];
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
#endif

} // namespace

struct BAASControlChannel::Impl {
    std::mutex lifecycle_mutex;

    BAASControlTransportMode mode = BAASControlTransportMode::INHERITED_HANDLES;
    std::string role = "app";
    std::size_t max_p0_queue = 256;
    std::size_t max_p1_queue = 2048;
    std::shared_ptr<BAASBattleControlToken> control_token;
    std::function<void(const std::string&)> on_shutdown_requested;
    std::unique_ptr<BAASIFrameCodec> codec;

#ifdef _WIN32
    HANDLE in_handle = INVALID_HANDLE_VALUE;
    HANDLE out_handle = INVALID_HANDLE_VALUE;
#else
    int in_fd = -1;
    int out_fd = -1;
    int wake_read_fd = -1;
    int wake_write_fd = -1;
    int writer_wake_read_fd = -1;
    int writer_wake_write_fd = -1;
#endif
    bool owns_handles = true;
    bool cancel_on_pipe_eof = false;
    bool in_is_pipe = false;

    std::atomic<bool> running{false};
    std::atomic<bool> stop_requested{false};
    std::atomic<bool> writer_abort{false};
    std::atomic<bool> write_broken{false};

    std::mutex handlers_mutex;
    std::map<std::string, BAASControlRpcHandler> handlers;

    std::mutex write_mutex;
    std::condition_variable write_cv;
    std::uint64_t next_seq = 0;
    std::deque<QueuedFrame> p0_queue;
    std::deque<QueuedFrame> p1_queue;
    std::optional<std::string> p2_latest;
    bool writer_stopping = false;
    bool drain_on_stop = true;

    std::mutex state_mutex;
    std::condition_variable reader_cv;
    std::condition_variable writer_cv;
    bool reader_exited = true;
    bool writer_exited = true;

    std::thread reader_thread;
    std::thread writer_thread;

    std::atomic<std::uint64_t> p0_sent{0};
    std::atomic<std::uint64_t> p1_sent{0};
    std::atomic<std::uint64_t> p2_sent{0};
    std::atomic<std::uint64_t> p0_dropped{0};
    std::atomic<std::uint64_t> p1_dropped{0};
    std::atomic<std::uint64_t> p2_coalesced{0};
    std::atomic<std::uint64_t> rpc_received{0};
    std::atomic<std::uint64_t> decode_errors{0};

    static thread_local Impl* tls_reader_owner;
    static thread_local Impl* tls_writer_owner;

    void register_builtin_handlers()
    {
        std::lock_guard<std::mutex> lock(handlers_mutex);
        handlers["host.ping"] = [this](const nlohmann::json&) {
            return BAASControlRpcResult::success({
                    {"ok", true},
                    {"pid", current_process_id()},
                    {"role", role},
                    {"ts_ms", current_epoch_ms()}
            });
        };

        handlers["host.info"] = [this](const nlohmann::json&) {
            std::vector<std::string> methods;
            {
                std::lock_guard<std::mutex> hlock(handlers_mutex);
                methods.reserve(handlers.size());
                for (const auto& [name, fn] : handlers) {
                    (void)fn;
                    methods.push_back(name);
                }
            }
            return BAASControlRpcResult::success({
                    {"ok", true},
                    {"role", role},
                    {"pid", current_process_id()},
                    {"protocol", std::string(PROTOCOL_NAME)},
                    {"transport_mode", std::string(transport_mode_name(mode))},
                    {"codec", codec ? codec->name() : std::string("ndjson")},
                    {"methods", std::move(methods)}
            });
        };

        handlers["host.set_log_level"] = [](const nlohmann::json& params) {
            if (!params.is_object() || !params.contains("level") || !params.at("level").is_string()) {
                return BAASControlRpcResult::failure(
                        kJsonRpcInvalidParams,
                        "Expected string param 'level'"
                );
            }
            std::string target;
            if (params.contains("target")) {
                if (!params.at("target").is_string()) {
                    return BAASControlRpcResult::failure(
                            kJsonRpcInvalidParams,
                            "Param 'target' must be a string"
                    );
                }
                target = params.at("target").get<std::string>();
            }
            BAASLogLevel parsed = BAASLogLevel::INFO;
            const std::string level_str = params.at("level").get<std::string>();
            if (!baas_try_parse_log_level(level_str, parsed)) {
                return BAASControlRpcResult::failure(
                        kJsonRpcInvalidParams,
                        "Unknown log level: " + level_str
                );
            }
            BAASLogSystem::set_level_filter(target, parsed);
            return BAASControlRpcResult::success({
                    {"ok", true},
                    {"target", target},
                    {"level", std::string(baas_log_level_name(parsed))}
            });
        };

        handlers["host.flush_logs"] = [](const nlohmann::json&) {
            BAASLogSystem::flush();
            return BAASControlRpcResult::success({{"ok", true}});
        };

        handlers["host.shutdown"] = [this](const nlohmann::json& params) {
            std::string reason = "host.shutdown";
            if (params.is_object() && params.contains("reason") && params.at("reason").is_string()) {
                reason = params.at("reason").get<std::string>();
            }
            if (control_token) {
                control_token->request_cancel(reason);
            }
            if (on_shutdown_requested) {
                try {
                    on_shutdown_requested(reason);
                } catch (...) {
                }
            }
            return BAASControlRpcResult::success({
                    {"ok", true},
                    {"stopping", true},
                    {"reason", reason}
            });
        };
    }

    bool enqueue_wire(
            std::string wire,
            BAASControlPriority priority
    )
    {
        if (write_broken.load(std::memory_order_acquire)) {
            return false;
        }
        std::lock_guard<std::mutex> lock(write_mutex);
        if (writer_stopping) {
            return false;
        }
        switch (priority) {
            case BAASControlPriority::P0_RPC_RESPONSE:
                if (p0_queue.size() >= max_p0_queue) {
                    p0_dropped.fetch_add(1, std::memory_order_relaxed);
                    return false;
                }
                p0_queue.push_back(QueuedFrame{++next_seq, std::move(wire)});
                break;
            case BAASControlPriority::P1_EVENT:
                if (p1_queue.size() >= max_p1_queue) {
                    p1_dropped.fetch_add(1, std::memory_order_relaxed);
                    return false;
                }
                p1_queue.push_back(QueuedFrame{++next_seq, std::move(wire)});
                break;
            case BAASControlPriority::P2_SNAPSHOT:
                if (p2_latest.has_value()) {
                    p2_coalesced.fetch_add(1, std::memory_order_relaxed);
                }
                p2_latest = std::move(wire);
                break;
        }
        write_cv.notify_one();
        return true;
    }

    bool enqueue_json(
            const nlohmann::json& obj,
            BAASControlPriority priority
    )
    {
        if (!codec) {
            return false;
        }
        std::string wire;
        if (!codec->encode(dump_json_safe(obj), wire)) {
            return false;
        }
        return enqueue_wire(std::move(wire), priority);
    }

    void send_rpc_error(
            const nlohmann::json& id,
            int code,
            const std::string& message
    )
    {
        const nlohmann::json resp = {
                {"jsonrpc", "2.0"},
                {"id", id},
                {"error", {{"code", code}, {"message", message}}}
        };
        (void)enqueue_json(resp, BAASControlPriority::P0_RPC_RESPONSE);
    }

    void handle_frame(const std::string& payload)
    {
        if (mode == BAASControlTransportMode::LEGACY_V1_STDIO) {
            const std::string trimmed = trim_ascii_whitespace(payload);
            if (trimmed == "stop" || trimmed == "exit" || trimmed == "{\"cmd\":\"stop\"}") {
                if (control_token) {
                    control_token->request_cancel("stop");
                }
                if (on_shutdown_requested) {
                    try {
                        on_shutdown_requested("stop");
                    } catch (...) {
                    }
                }
                return;
            }
        }

        nlohmann::json msg;
        try {
            msg = nlohmann::json::parse(payload);
        } catch (const nlohmann::json::exception& err) {
            decode_errors.fetch_add(1, std::memory_order_relaxed);
            if (mode != BAASControlTransportMode::LEGACY_V1_STDIO) {
                send_rpc_error(nullptr, kJsonRpcParseError, std::string("Parse error: ") + err.what());
            }
            return;
        }

        if (!msg.is_object() || !msg.contains("method") || !msg.at("method").is_string()) {
            decode_errors.fetch_add(1, std::memory_order_relaxed);
            const nlohmann::json id = msg.is_object() && msg.contains("id") ? msg.at("id") : nullptr;
            if (msg.is_object() && msg.contains("id")) {
                send_rpc_error(id, kJsonRpcInvalidRequest, "Invalid JSON-RPC request");
            }
            return;
        }

        rpc_received.fetch_add(1, std::memory_order_relaxed);
        const bool has_id = msg.contains("id");
        const nlohmann::json id = has_id ? msg.at("id") : nullptr;
        const std::string method = msg.at("method").get<std::string>();
        const nlohmann::json params =
                msg.contains("params") ? msg.at("params") : nlohmann::json::object();

        BAASControlRpcHandler handler;
        {
            std::lock_guard<std::mutex> lock(handlers_mutex);
            const auto it = handlers.find(method);
            if (it != handlers.end()) {
                handler = it->second;
            }
        }

        if (!handler) {
            if (has_id) {
                send_rpc_error(id, kJsonRpcMethodNotFound, "Method not found: " + method);
            }
            return;
        }

        BAASControlRpcResult res;
        try {
            res = handler(params);
        } catch (const std::exception& err) {
            res = BAASControlRpcResult::failure(kJsonRpcInternalError, err.what());
        } catch (...) {
            res = BAASControlRpcResult::failure(kJsonRpcInternalError, "Unhandled RPC exception");
        }

        if (!has_id) {
            return;
        }
        if (res.ok) {
            const nlohmann::json resp = {
                    {"jsonrpc", "2.0"},
                    {"id", id},
                    {"result", std::move(res.result)}
            };
            (void)enqueue_json(resp, BAASControlPriority::P0_RPC_RESPONSE);
        } else {
            send_rpc_error(id, res.error_code, res.error_message);
        }
    }

    bool write_all_bytes(const std::string& data) noexcept
    {
        std::size_t offset = 0;
        while (offset < data.size()) {
            if (writer_abort.load(std::memory_order_acquire)) {
                return false;
            }
#ifdef _WIN32
            if (!is_valid_win_handle(out_handle)) {
                return false;
            }
            const DWORD chunk = static_cast<DWORD>(
                    std::min<std::size_t>(data.size() - offset, 65536U)
            );
            DWORD written = 0;
            if (!WriteFile(out_handle, data.data() + offset, chunk, &written, nullptr) || written == 0) {
                return false;
            }
            offset += static_cast<std::size_t>(written);
#else
            if (out_fd < 0) {
                return false;
            }
            const ssize_t written = ::write(out_fd, data.data() + offset, data.size() - offset);
            if (written > 0) {
                offset += static_cast<std::size_t>(written);
                continue;
            }
            if (written == 0) {
                return false;
            }
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                std::array<pollfd, 2> fds{{
                        {out_fd, POLLOUT, 0},
                        {writer_wake_read_fd, POLLIN, 0}
                }};
                const int ready = ::poll(fds.data(), writer_wake_read_fd >= 0 ? 2 : 1, -1);
                if (ready < 0) {
                    if (errno == EINTR) {
                        continue;
                    }
                    return false;
                }
                if (writer_abort.load(std::memory_order_acquire) ||
                    (writer_wake_read_fd >= 0 && (fds[1].revents & (POLLIN | POLLERR | POLLHUP)))) {
                    return false;
                }
                if (fds[0].revents & (POLLERR | POLLHUP | POLLNVAL)) {
                    return false;
                }
                continue;
            }
            return false;
#endif
        }
        return true;
    }

    void reader_loop()
    {
        struct ReaderScope {
            Impl* prev = nullptr;
            explicit ReaderScope(Impl* self) noexcept
                : prev(tls_reader_owner)
            {
                tls_reader_owner = self;
            }
            ~ReaderScope() noexcept
            {
                tls_reader_owner = prev;
            }
        };
        const ReaderScope scope(this);

        std::string rx_buffer;
        std::array<char, 4096> chunk{};
        bool discarding_oversized_line = false;
        bool reached_eof = false;

        while (!stop_requested.load(std::memory_order_acquire)) {
            std::size_t bytes_read = 0;
#ifdef _WIN32
            if (!is_valid_win_handle(in_handle)) {
                break;
            }
            DWORD got = 0;
            const BOOL ok = ReadFile(
                    in_handle,
                    chunk.data(),
                    static_cast<DWORD>(chunk.size()),
                    &got,
                    nullptr
            );
            if (!ok || got == 0) {
                reached_eof = true;
                break;
            }
            bytes_read = static_cast<std::size_t>(got);
#else
            if (in_fd < 0) {
                break;
            }
            std::array<pollfd, 2> fds{{
                    {in_fd, POLLIN, 0},
                    {wake_read_fd, POLLIN, 0}
            }};
            const int ready = ::poll(fds.data(), wake_read_fd >= 0 ? 2 : 1, -1);
            if (ready < 0) {
                if (errno == EINTR) {
                    continue;
                }
                reached_eof = true;
                break;
            }
            if (wake_read_fd >= 0 && (fds[1].revents & (POLLIN | POLLERR | POLLHUP))) {
                break;
            }
            if (fds[0].revents & (POLLERR | POLLNVAL)) {
                reached_eof = true;
                break;
            }
            if (fds[0].revents & (POLLIN | POLLHUP)) {
                const ssize_t got = ::read(in_fd, chunk.data(), chunk.size());
                if (got < 0) {
                    if (errno == EINTR) {
                        continue;
                    }
                    reached_eof = true;
                    break;
                }
                if (got == 0) {
                    reached_eof = true;
                    break;
                }
                bytes_read = static_cast<std::size_t>(got);
            } else {
                continue;
            }
#endif
            std::string_view incoming(chunk.data(), bytes_read);
            if (discarding_oversized_line) {
                const std::size_t nl = incoming.find('\n');
                if (nl == std::string_view::npos) {
                    continue;
                }
                discarding_oversized_line = false;
                incoming.remove_prefix(nl + 1U);
            }
            if (!incoming.empty()) {
                rx_buffer.append(incoming.data(), incoming.size());
            }

            for (;;) {
                const bool had_newline = (rx_buffer.find('\n') != std::string::npos);
                BAASFrameDecodeResult decoded = codec->try_decode(rx_buffer);
                if (decoded.status == BAASFrameDecodeStatus::NEED_MORE_DATA) {
                    break;
                }
                if (decoded.status == BAASFrameDecodeStatus::FRAME_READY) {
                    handle_frame(decoded.payload);
                    continue;
                }
                if (decoded.status == BAASFrameDecodeStatus::FRAME_TOO_LARGE && !had_newline) {
                    // Discard remaining bytes of this unterminated oversized line through the next '\n'.
                    discarding_oversized_line = true;
                }
                decode_errors.fetch_add(1, std::memory_order_relaxed);
                BAAS_LOG_WARN(kControlLog, "control.frame_decode_error", "error", decoded.error_message);
                if (mode != BAASControlTransportMode::LEGACY_V1_STDIO) {
                    send_rpc_error(nullptr, kJsonRpcInvalidRequest, decoded.error_message);
                }
            }
        }

        if (reached_eof && cancel_on_pipe_eof && in_is_pipe &&
            !stop_requested.load(std::memory_order_acquire)) {
            if (control_token) {
                try {
                    control_token->request_cancel("pipe_eof");
                } catch (...) {
                }
            }
            if (on_shutdown_requested) {
                try {
                    on_shutdown_requested("pipe_eof");
                } catch (...) {
                }
            }
        }

        {
            std::lock_guard<std::mutex> lock(state_mutex);
            reader_exited = true;
        }
        reader_cv.notify_all();
    }

    void writer_loop()
    {
        struct WriterScope {
            Impl* prev = nullptr;
            explicit WriterScope(Impl* self) noexcept
                : prev(tls_writer_owner)
            {
                tls_writer_owner = self;
            }
            ~WriterScope() noexcept
            {
                tls_writer_owner = prev;
            }
        };
        const WriterScope scope(this);

        for (;;) {
            std::string wire;
            BAASControlPriority chosen = BAASControlPriority::P1_EVENT;
            {
                std::unique_lock<std::mutex> lock(write_mutex);
                write_cv.wait(lock, [this]() {
                    return writer_stopping || !p0_queue.empty() || !p1_queue.empty() ||
                           p2_latest.has_value();
                });

                if (writer_stopping &&
                    (!drain_on_stop ||
                     (p0_queue.empty() && p1_queue.empty() && !p2_latest.has_value()))) {
                    break;
                }

                // Causal priority selection:
                // 1) Drain any causally earlier P1 event before a P0 ACK (Req -> Event -> ACK).
                // 2) Otherwise P0 preempts later P1 events and all P2 snapshots.
                // 3) P2 snapshots emit only when P0 and P1 are empty.
                if (!p0_queue.empty()) {
                    if (!p1_queue.empty() && p1_queue.front().seq < p0_queue.front().seq) {
                        wire = std::move(p1_queue.front().wire);
                        p1_queue.pop_front();
                        chosen = BAASControlPriority::P1_EVENT;
                    } else {
                        wire = std::move(p0_queue.front().wire);
                        p0_queue.pop_front();
                        chosen = BAASControlPriority::P0_RPC_RESPONSE;
                    }
                } else if (!p1_queue.empty()) {
                    wire = std::move(p1_queue.front().wire);
                    p1_queue.pop_front();
                    chosen = BAASControlPriority::P1_EVENT;
                } else if (p2_latest.has_value()) {
                    wire = std::move(*p2_latest);
                    p2_latest.reset();
                    chosen = BAASControlPriority::P2_SNAPSHOT;
                } else {
                    continue;
                }
            }

            if (!write_all_bytes(wire)) {
                write_broken.store(true, std::memory_order_release);
                break;
            }
            switch (chosen) {
                case BAASControlPriority::P0_RPC_RESPONSE:
                    p0_sent.fetch_add(1, std::memory_order_relaxed);
                    break;
                case BAASControlPriority::P1_EVENT:
                    p1_sent.fetch_add(1, std::memory_order_relaxed);
                    break;
                case BAASControlPriority::P2_SNAPSHOT:
                    p2_sent.fetch_add(1, std::memory_order_relaxed);
                    break;
            }
        }

        {
            std::lock_guard<std::mutex> lock(state_mutex);
            writer_exited = true;
        }
        writer_cv.notify_all();
    }

    void close_handles() noexcept
    {
#ifdef _WIN32
        if (owns_handles) {
            if (is_valid_win_handle(in_handle)) {
                CloseHandle(in_handle);
            }
            if (is_valid_win_handle(out_handle)) {
                CloseHandle(out_handle);
            }
        }
        in_handle = INVALID_HANDLE_VALUE;
        out_handle = INVALID_HANDLE_VALUE;
#else
        if (wake_read_fd >= 0) {
            ::close(wake_read_fd);
            wake_read_fd = -1;
        }
        if (wake_write_fd >= 0) {
            ::close(wake_write_fd);
            wake_write_fd = -1;
        }
        if (writer_wake_read_fd >= 0) {
            ::close(writer_wake_read_fd);
            writer_wake_read_fd = -1;
        }
        if (writer_wake_write_fd >= 0) {
            ::close(writer_wake_write_fd);
            writer_wake_write_fd = -1;
        }
        if (owns_handles) {
            if (in_fd >= 0) {
                ::close(in_fd);
            }
            if (out_fd >= 0) {
                ::close(out_fd);
            }
        }
        in_fd = -1;
        out_fd = -1;
#endif
    }

    void stop_locked(bool drain_outbound) noexcept
    {
        stop_requested.store(true, std::memory_order_release);

        if (reader_thread.joinable()) {
#ifdef _WIN32
            cancel_win32_thread_io(in_handle, reader_thread, state_mutex, reader_cv, reader_exited);
#else
            notify_posix_pipe(wake_write_fd);
#endif
            reader_thread.join();
        }

        if (writer_thread.joinable()) {
            {
                std::lock_guard<std::mutex> lock(write_mutex);
                drain_on_stop = drain_outbound;
                writer_stopping = true;
            }
            if (!drain_outbound) {
                writer_abort.store(true, std::memory_order_release);
#ifndef _WIN32
                notify_posix_pipe(writer_wake_write_fd);
#endif
            }
            write_cv.notify_all();

            const auto wait_limit =
                    drain_outbound ? std::chrono::milliseconds(2000) : std::chrono::milliseconds(5);
            bool exited = false;
            {
                std::unique_lock<std::mutex> lock(state_mutex);
                exited = writer_cv.wait_for(
                        lock,
                        wait_limit,
                        [this]() { return writer_exited; }
                );
            }
            if (!exited) {
                writer_abort.store(true, std::memory_order_release);
#ifdef _WIN32
                cancel_win32_thread_io(out_handle, writer_thread, state_mutex, writer_cv, writer_exited);
#else
                notify_posix_pipe(writer_wake_write_fd);
#endif
            }
            writer_thread.join();
        }

        running.store(false, std::memory_order_release);
        close_handles();
    }
};

thread_local BAASControlChannel::Impl* BAASControlChannel::Impl::tls_reader_owner = nullptr;
thread_local BAASControlChannel::Impl* BAASControlChannel::Impl::tls_writer_owner = nullptr;

BAASControlChannel::BAASControlChannel()
    : impl_(std::make_unique<Impl>())
{
    impl_->register_builtin_handlers();
}

BAASControlChannel::~BAASControlChannel() noexcept
{
    stop(true);
}

void BAASControlChannel::start(BAASControlChannelConfig config)
{
    std::lock_guard<std::mutex> life_lock(impl_->lifecycle_mutex);
    if (impl_->running.load(std::memory_order_acquire) ||
        impl_->reader_thread.joinable() || impl_->writer_thread.joinable()) {
        impl_->stop_locked(true);
    }

    impl_->mode = config.mode;
    impl_->cancel_on_pipe_eof = config.cancel_on_pipe_eof;
    impl_->in_is_pipe = false;
    impl_->role = config.role.empty() ? std::string("app") : std::move(config.role);
    impl_->max_p0_queue = config.max_p0_queue == 0 ? 256U : config.max_p0_queue;
    impl_->max_p1_queue = config.max_p1_queue == 0 ? 2048U : config.max_p1_queue;
    impl_->control_token = std::move(config.control_token);
    impl_->on_shutdown_requested = std::move(config.on_shutdown_requested);
    impl_->codec = config.codec ? std::move(config.codec) : std::make_unique<BAASNdjsonFrameCodec>();
    impl_->stop_requested.store(false, std::memory_order_release);
    impl_->writer_abort.store(false, std::memory_order_release);
    impl_->write_broken.store(false, std::memory_order_release);

    {
        std::lock_guard<std::mutex> lock(impl_->write_mutex);
        impl_->writer_stopping = false;
        impl_->drain_on_stop = true;
        impl_->p0_queue.clear();
        impl_->p1_queue.clear();
        impl_->p2_latest.reset();
        impl_->next_seq = 0;
    }

#ifdef _WIN32
    if (config.mode == BAASControlTransportMode::INHERITED_HANDLES) {
        const HANDLE in_h = reinterpret_cast<HANDLE>(config.in_handle);
        const HANDLE out_h = reinterpret_cast<HANDLE>(config.out_handle);
        if (!is_valid_win_handle(in_h) || !is_valid_win_handle(out_h)) {
            throw ValueError("INHERITED_HANDLES requires valid in_handle and out_handle");
        }
        // FIRST ACTION: immediately strip inheritability so grandchild processes never hold pipes open.
        if (!SetHandleInformation(in_h, HANDLE_FLAG_INHERIT, 0) ||
            !SetHandleInformation(out_h, HANDLE_FLAG_INHERIT, 0)) {
            throw RuntimeError("Failed to strip inheritability from control channel handles");
        }
        impl_->in_handle = in_h;
        impl_->out_handle = out_h;
        impl_->owns_handles = config.take_handle_ownership;
    } else {
        const HANDLE raw_in = config.in_handle >= 0
                                      ? reinterpret_cast<HANDLE>(config.in_handle)
                                      : GetStdHandle(STD_INPUT_HANDLE);
        const HANDLE raw_out = config.out_handle >= 0
                                       ? reinterpret_cast<HANDLE>(config.out_handle)
                                       : GetStdHandle(STD_OUTPUT_HANDLE);
        impl_->in_handle = duplicate_non_inheritable(raw_in);
        impl_->out_handle = duplicate_non_inheritable(raw_out);
        impl_->owns_handles = true;
        if (config.mode != BAASControlTransportMode::LEGACY_V1_STDIO &&
            (!is_valid_win_handle(impl_->in_handle) || !is_valid_win_handle(impl_->out_handle))) {
            impl_->close_handles();
            throw RuntimeError("Failed to duplicate stdio handles for control channel");
        }
        if (config.mode == BAASControlTransportMode::GUARDED_STDIO && config.out_handle < 0) {
            std::fflush(stdout);
            const int err_fd = _fileno(stderr);
            const int out_fd = _fileno(stdout);
            if (err_fd >= 0 && out_fd >= 0) {
                (void)_dup2(err_fd, out_fd);
            } else {
                const HANDLE err_h = GetStdHandle(STD_ERROR_HANDLE);
                if (is_valid_win_handle(err_h)) {
                    (void)SetStdHandle(STD_OUTPUT_HANDLE, err_h);
                }
            }
        }
    }
    impl_->in_is_pipe = is_valid_win_handle(impl_->in_handle) &&
                        (GetFileType(impl_->in_handle) == FILE_TYPE_PIPE);
#else
    (void)std::signal(SIGPIPE, SIG_IGN);
    if (!create_nonblocking_cloexec_pipe(impl_->wake_read_fd, impl_->wake_write_fd) ||
        !create_nonblocking_cloexec_pipe(impl_->writer_wake_read_fd, impl_->writer_wake_write_fd)) {
        impl_->close_handles();
        throw RuntimeError("Failed to create control channel wakeup pipes");
    }

    if (config.mode == BAASControlTransportMode::INHERITED_HANDLES) {
        const int in_fd = static_cast<int>(config.in_handle);
        const int out_fd = static_cast<int>(config.out_handle);
        if (in_fd < 0 || out_fd < 0) {
            impl_->close_handles();
            throw ValueError("INHERITED_HANDLES requires valid in_fd and out_fd");
        }
        // FIRST ACTION: immediately set FD_CLOEXEC so grandchild processes never inherit pipes.
        if (::fcntl(in_fd, F_SETFD, FD_CLOEXEC) != 0 || ::fcntl(out_fd, F_SETFD, FD_CLOEXEC) != 0) {
            impl_->close_handles();
            throw RuntimeError("Failed to set FD_CLOEXEC on control channel descriptors");
        }
        impl_->in_fd = in_fd;
        impl_->out_fd = out_fd;
        impl_->owns_handles = config.take_handle_ownership;
    } else {
        const int src_in = config.in_handle >= 0 ? static_cast<int>(config.in_handle) : STDIN_FILENO;
        const int src_out = config.out_handle >= 0 ? static_cast<int>(config.out_handle) : STDOUT_FILENO;
        impl_->in_fd = ::fcntl(src_in, F_DUPFD_CLOEXEC, 3);
        impl_->out_fd = ::fcntl(src_out, F_DUPFD_CLOEXEC, 3);
        impl_->owns_handles = true;
        if (config.mode != BAASControlTransportMode::LEGACY_V1_STDIO &&
            (impl_->in_fd < 0 || impl_->out_fd < 0)) {
            impl_->close_handles();
            throw RuntimeError("Failed to duplicate stdio descriptors for control channel");
        }
        if (config.mode == BAASControlTransportMode::GUARDED_STDIO && config.out_handle < 0) {
            std::fflush(stdout);
            (void)::dup2(STDERR_FILENO, STDOUT_FILENO);
        }
    }
    if (impl_->in_fd >= 0) {
        struct stat st{};
        impl_->in_is_pipe = (::fstat(impl_->in_fd, &st) == 0 && S_ISFIFO(st.st_mode));
    }
    if (impl_->out_fd >= 0) {
        const int out_flags = ::fcntl(impl_->out_fd, F_GETFL, 0);
        if (out_flags >= 0) {
            (void)::fcntl(impl_->out_fd, F_SETFL, out_flags | O_NONBLOCK);
        }
    }
#endif

    {
        std::lock_guard<std::mutex> lock(impl_->state_mutex);
        impl_->reader_exited = false;
        impl_->writer_exited = false;
    }

    // Mark running BEFORE starting threads so early RPC handlers can emit P1 events immediately.
    impl_->running.store(true, std::memory_order_release);
    try {
        Impl* raw_impl = impl_.get();
        impl_->writer_thread = std::thread([raw_impl]() { raw_impl->writer_loop(); });
        impl_->reader_thread = std::thread([raw_impl]() { raw_impl->reader_loop(); });
    } catch (...) {
        impl_->stop_locked(false);
        throw;
    }
}

void BAASControlChannel::stop(bool drain_outbound) noexcept
{
    impl_->stop_requested.store(true, std::memory_order_release);
    // If called re-entrantly from reader/writer thread (e.g. inside on_shutdown_requested),
    // return immediately so handle_frame finishes enqueuing its ACK and owner teardown drains/joins.
    if (Impl::tls_reader_owner == impl_.get() || Impl::tls_writer_owner == impl_.get()) {
        return;
    }
    std::lock_guard<std::mutex> life_lock(impl_->lifecycle_mutex);
    impl_->stop_locked(drain_outbound);
}

bool BAASControlChannel::is_running() const noexcept
{
    return impl_->running.load(std::memory_order_acquire);
}

BAASControlTransportMode BAASControlChannel::transport_mode() const noexcept
{
    return impl_->mode;
}

void BAASControlChannel::register_method(
        std::string method,
        BAASControlRpcHandler handler
)
{
    std::lock_guard<std::mutex> lock(impl_->handlers_mutex);
    impl_->handlers[std::move(method)] = std::move(handler);
}

bool BAASControlChannel::send_notification(
        const std::string& method,
        const nlohmann::json& params,
        BAASControlPriority priority
)
{
    if (!impl_->running.load(std::memory_order_acquire)) {
        return false;
    }
    const nlohmann::json msg = {
            {"jsonrpc", "2.0"},
            {"method", method},
            {"params", params}
    };
    return impl_->enqueue_json(msg, priority);
}

bool BAASControlChannel::send_raw_json(
        const nlohmann::json& payload,
        BAASControlPriority priority
)
{
    if (!impl_->running.load(std::memory_order_acquire)) {
        return false;
    }
    return impl_->enqueue_json(payload, priority);
}

BAASControlChannelStats BAASControlChannel::stats() const noexcept
{
    return BAASControlChannelStats{
            impl_->p0_sent.load(std::memory_order_relaxed),
            impl_->p1_sent.load(std::memory_order_relaxed),
            impl_->p2_sent.load(std::memory_order_relaxed),
            impl_->p0_dropped.load(std::memory_order_relaxed),
            impl_->p1_dropped.load(std::memory_order_relaxed),
            impl_->p2_coalesced.load(std::memory_order_relaxed),
            impl_->rpc_received.load(std::memory_order_relaxed),
            impl_->decode_errors.load(std::memory_order_relaxed)
    };
}

std::intptr_t BAASControlChannel::native_in_handle() const noexcept
{
#ifdef _WIN32
    return is_valid_win_handle(impl_->in_handle)
                   ? reinterpret_cast<std::intptr_t>(impl_->in_handle)
                   : -1;
#else
    return static_cast<std::intptr_t>(impl_->in_fd);
#endif
}

std::intptr_t BAASControlChannel::native_out_handle() const noexcept
{
#ifdef _WIN32
    return is_valid_win_handle(impl_->out_handle)
                   ? reinterpret_cast<std::intptr_t>(impl_->out_handle)
                   : -1;
#else
    return static_cast<std::intptr_t>(impl_->out_fd);
#endif
}

std::string_view BAASControlChannel::transport_mode_name(BAASControlTransportMode mode) noexcept
{
    switch (mode) {
        case BAASControlTransportMode::INHERITED_HANDLES:
            return "inherited_handles";
        case BAASControlTransportMode::GUARDED_STDIO:
            return "guarded_stdio";
        case BAASControlTransportMode::LEGACY_V1_STDIO:
            return "legacy_v1_stdio";
    }
    return "unknown";
}

BAAS_NAMESPACE_END
