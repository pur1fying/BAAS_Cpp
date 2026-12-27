#include "host/BAASControlChannel.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <mutex>
#include <optional>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <fcntl.h>
#include <io.h>
#include <share.h>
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
#include "HostOsUtil.h"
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
constexpr std::size_t kReadChunkBytes = 65536U;
constexpr std::size_t kMaxTerminalQueue = 256U;
constexpr std::size_t kMaxTerminalQueueBytes = 16U * 1024U * 1024U;

template <typename T>
struct ScopedTlsPtr {
    T*& slot;
    T* prev;
    ScopedTlsPtr(T*& target, T* value) noexcept : slot(target), prev(target) { slot = value; }
    ~ScopedTlsPtr() noexcept { slot = prev; }
};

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
    return std::string(input.substr(first, input.find_last_not_of(" \t\r\n") - first + 1U));
}

bool is_terminal_lifecycle_event(const std::string& method, const nlohmann::json& params) noexcept
{
    if (method != "event" || !params.is_object()) {
        return false;
    }
    const auto it = params.find("kind");
    if (it == params.end() || !it->is_string()) {
        return false;
    }
    const std::string& kind = it->get_ref<const std::string&>();
    return kind == "run-completed" || kind == "run-cancelled" || kind == "run-failed";
}

bool is_valid_jsonrpc_id(const nlohmann::json& value) noexcept
{
    return value.is_null() || value.is_string() || value.is_number();
}

struct QueuedFrame {
    BAASControlPriority stat_priority = BAASControlPriority::P1_EVENT;
    std::uint64_t enqueue_seq = 0;
    std::string wire;
};

struct BoundedLane {
    std::deque<QueuedFrame> queue;
    std::size_t bytes = 0;

    bool try_push(
            std::string&& wire,
            BAASControlPriority stat,
            std::uint64_t seq,
            std::size_t max_len,
            std::size_t max_bytes
    )
    {
        if (queue.size() >= max_len || (bytes + wire.size() > max_bytes && !queue.empty())) {
            return false;
        }
        bytes += wire.size();
        queue.push_back(QueuedFrame{stat, seq, std::move(wire)});
        return true;
    }

    QueuedFrame pop()
    {
        QueuedFrame f = std::move(queue.front());
        queue.pop_front();
        bytes -= f.wire.size();
        return f;
    }

    void clear() noexcept
    {
        queue.clear();
        bytes = 0;
    }
};

#ifdef _WIN32
void cancel_win32_thread_io(
        HANDLE io_handle,
        std::thread& worker,
        const std::atomic<bool>& in_blocking_io,
        std::mutex& state_mutex,
        std::condition_variable& cv,
        bool& exited_flag
) noexcept
{
    const HANDLE native = static_cast<HANDLE>(worker.native_handle());
    int fast_yields = 0;
    for (;;) {
        {
            std::lock_guard<std::mutex> lock(state_mutex);
            if (exited_flag) {
                return;
            }
        }
        if (in_blocking_io.load(std::memory_order_seq_cst)) {
            if (host_os::is_valid_win_handle(io_handle)) {
                (void)CancelIoEx(io_handle, nullptr);
            }
            if (host_os::is_valid_win_handle(native)) {
                (void)CancelSynchronousIo(native);
            }
        }
        if (fast_yields < 32) {
            ++fast_yields;
            SwitchToThread();
            continue;
        }
        std::unique_lock<std::mutex> lock(state_mutex);
        if (cv.wait_for(lock, std::chrono::milliseconds(1), [&]() { return exited_flag; })) {
            return;
        }
    }
}

void redirect_guarded_stdio_win(bool redirect_out, bool redirect_in) noexcept
{
    if (redirect_out) {
        std::fflush(stdout);
        const int err_fd = _fileno(stderr);
        const int out_fd = _fileno(stdout);
        if (err_fd >= 0 && out_fd >= 0) {
            (void)_dup2(err_fd, out_fd);
        } else if (const HANDLE err_h = GetStdHandle(STD_ERROR_HANDLE); host_os::is_valid_win_handle(err_h)) {
            (void)SetStdHandle(STD_OUTPUT_HANDLE, err_h);
        }
    }
    if (redirect_in) {
        const int in_fd = _fileno(stdin);
        int nul_fd = -1;
        if (in_fd >= 0 && _sopen_s(&nul_fd, "NUL", _O_RDONLY | _O_NOINHERIT, _SH_DENYNO, 0) == 0 && nul_fd >= 0) {
            (void)_dup2(nul_fd, in_fd);
            (void)_close(nul_fd);
            if (const HANDLE h = GetStdHandle(STD_INPUT_HANDLE); host_os::is_valid_win_handle(h)) {
                (void)SetHandleInformation(h, HANDLE_FLAG_INHERIT, 0);
            }
        } else {
            if (nul_fd >= 0) {
                (void)_close(nul_fd);
            }
            const HANDLE nul_h = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                             nullptr, OPEN_EXISTING, 0, nullptr);
            if (host_os::is_valid_win_handle(nul_h)) {
                (void)SetStdHandle(STD_INPUT_HANDLE, nul_h);
            }
        }
    }
}
#endif

} // namespace

struct BAASControlChannel::Impl {
    std::mutex lifecycle_mutex;

    std::atomic<BAASControlTransportMode> mode{BAASControlTransportMode::INHERITED_HANDLES};
    std::string role = "app";
    std::size_t max_p0_queue = 256;
    std::size_t max_p1_queue = 2048;
    std::size_t max_queue_bytes = 32U * 1024U * 1024U;
    std::atomic<std::size_t> max_frame_bytes{BAASNdjsonLineFramer::DEFAULT_MAX_FRAME_BYTES};
    std::shared_ptr<BAASBattleControlToken> control_token;
    std::function<void(const std::string&)> on_shutdown_requested;

#ifdef _WIN32
    HANDLE in_raw = INVALID_HANDLE_VALUE;
    HANDLE out_raw = INVALID_HANDLE_VALUE;
    host_os::ScopedHandle owned_in;
    host_os::ScopedHandle owned_out;
    std::atomic<bool> in_blocking_read{false};
    std::atomic<bool> in_blocking_write{false};
#else
    int in_raw = -1;
    int out_raw = -1;
    host_os::ScopedFd owned_in;
    host_os::ScopedFd owned_out;
    host_os::ScopedFd wake_read_fd;
    host_os::ScopedFd wake_write_fd;
    host_os::ScopedFd writer_wake_read_fd;
    host_os::ScopedFd writer_wake_write_fd;
    int saved_out_flags = -1;
    bool out_nonblock_applied = false;
#endif
    std::atomic<std::intptr_t> exposed_in_handle{-1};
    std::atomic<std::intptr_t> exposed_out_handle{-1};
    bool cancel_on_pipe_eof = false;
    bool in_is_pipe = false;

    std::atomic<bool> running{false};
    std::atomic<bool> stop_requested{false};
    std::atomic<bool> writer_abort{false};
    std::atomic<bool> write_broken{false};

    std::mutex handlers_mutex;
    std::unordered_map<std::string, BAASControlRpcHandler> handlers;

    std::mutex write_mutex;
    std::condition_variable write_cv;
    std::uint64_t next_enqueue_seq = 0;
    BoundedLane p0_lane;
    BoundedLane terminal_lane;
    BoundedLane p1_lane;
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

    std::atomic<std::uint64_t> p0_sent{0}, p1_sent{0}, p2_sent{0};
    std::atomic<std::uint64_t> p0_dropped{0}, p1_dropped{0}, p2_coalesced{0};
    std::atomic<std::uint64_t> rpc_received{0}, decode_errors{0};

    static thread_local Impl* tls_reader_owner;
    static thread_local Impl* tls_writer_owner;
    static thread_local Impl* tls_in_rpc_handler;

    void register_builtin_handlers()
    {
        std::lock_guard<std::mutex> lock(handlers_mutex);
        handlers["host.ping"] = [this](const nlohmann::json&) {
            return BAASControlRpcResult::success({
                    {"ok", true}, {"pid", host_os::current_process_id()},
                    {"role", role}, {"ts_ms", host_os::current_epoch_ms()}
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
                    {"ok", true}, {"role", role}, {"pid", host_os::current_process_id()},
                    {"protocol", std::string(PROTOCOL_NAME)},
                    {"transport_mode", std::string(transport_mode_name(mode.load(std::memory_order_acquire)))},
                    {"codec", "ndjson"}, {"methods", std::move(methods)}
            });
        };
        handlers["host.set_log_level"] = [](const nlohmann::json& params) {
            if (!params.is_object()) {
                return BAASControlRpcResult::failure(kJsonRpcInvalidParams, "Expected object params");
            }
            const auto lit = params.find("level");
            if (lit == params.end() || !lit->is_string()) {
                return BAASControlRpcResult::failure(kJsonRpcInvalidParams, "Expected string param 'level'");
            }
            std::string target;
            if (const auto tit = params.find("target"); tit != params.end()) {
                if (!tit->is_string()) {
                    return BAASControlRpcResult::failure(kJsonRpcInvalidParams, "Param 'target' must be a string");
                }
                target = tit->get_ref<const std::string&>();
            }
            BAASLogLevel parsed = BAASLogLevel::INFO;
            const std::string& level_str = lit->get_ref<const std::string&>();
            if (!baas_try_parse_log_level(level_str, parsed)) {
                return BAASControlRpcResult::failure(kJsonRpcInvalidParams, "Unknown log level: " + level_str);
            }
            BAASLogSystem::set_level_filter(target, parsed);
            return BAASControlRpcResult::success({
                    {"ok", true}, {"target", target}, {"level", std::string(baas_log_level_name(parsed))}
            });
        };
        handlers["host.flush_logs"] = [](const nlohmann::json&) {
            BAASLogSystem::flush();
            return BAASControlRpcResult::success({{"ok", true}});
        };
        handlers["host.shutdown"] = [this](const nlohmann::json& params) {
            std::string reason = "host.shutdown";
            if (params.is_object()) {
                if (const auto it = params.find("reason"); it != params.end() && it->is_string()) {
                    reason = it->get_ref<const std::string&>();
                }
            }
            notify_cancel(reason);
            return BAASControlRpcResult::success({{"ok", true}, {"stopping", true}, {"reason", reason}});
        };
    }

    void notify_cancel(const std::string& reason) noexcept
    {
        if (control_token) {
            try {
                control_token->request_cancel(reason);
            } catch (...) {
            }
        }
        if (on_shutdown_requested) {
            try {
                on_shutdown_requested(reason);
            } catch (...) {
            }
        }
    }

    bool enqueue_wire(std::string wire, BAASControlPriority priority)
    {
        if (write_broken.load(std::memory_order_acquire)) {
            return false;
        }
        const bool from_rpc = (tls_in_rpc_handler == this);
        bool accepted = false;
        bool warn_p0 = false;
        bool warn_p1 = false;
        {
            std::lock_guard<std::mutex> lock(write_mutex);
            if (writer_stopping) {
                return false;
            }
            if (priority == BAASControlPriority::P2_SNAPSHOT) {
                if (p2_latest.has_value()) {
                    p2_coalesced.fetch_add(1, std::memory_order_relaxed);
                }
                p2_latest = std::move(wire);
                accepted = true;
            } else if (priority == BAASControlPriority::P0_RPC_RESPONSE || from_rpc) {
                const auto stat = (priority == BAASControlPriority::P0_RPC_RESPONSE)
                                          ? BAASControlPriority::P0_RPC_RESPONSE
                                          : BAASControlPriority::P1_EVENT;
                accepted = p0_lane.try_push(
                        std::move(wire), stat, ++next_enqueue_seq, max_p0_queue, max_queue_bytes);
                if (!accepted) {
                    auto& ctr = (stat == BAASControlPriority::P0_RPC_RESPONSE) ? p0_dropped : p1_dropped;
                    const bool first = (ctr.fetch_add(1, std::memory_order_relaxed) == 0);
                    warn_p0 = first && (stat == BAASControlPriority::P0_RPC_RESPONSE);
                    warn_p1 = first && (stat != BAASControlPriority::P0_RPC_RESPONSE);
                }
            } else if (priority == BAASControlPriority::P1_TERMINAL) {
                accepted = terminal_lane.try_push(
                        std::move(wire), BAASControlPriority::P1_EVENT, ++next_enqueue_seq,
                        kMaxTerminalQueue, kMaxTerminalQueueBytes);
                if (!accepted) {
                    warn_p1 = (p1_dropped.fetch_add(1, std::memory_order_relaxed) == 0);
                }
            } else {
                accepted = p1_lane.try_push(
                        std::move(wire), BAASControlPriority::P1_EVENT, ++next_enqueue_seq,
                        max_p1_queue, max_queue_bytes);
                if (!accepted) {
                    warn_p1 = (p1_dropped.fetch_add(1, std::memory_order_relaxed) == 0);
                }
            }
        }
        if (accepted) {
            write_cv.notify_one();
            return true;
        }
        if (warn_p0) {
            BAAS_LOG_WARN(kControlLog, "control.p0_queue_overflow");
        } else if (warn_p1) {
            BAAS_LOG_WARN(kControlLog, "control.p1_queue_overflow");
        }
        return false;
    }

    bool enqueue_json(const nlohmann::json& obj, BAASControlPriority priority)
    {
        const BAASNdjsonLineFramer enc(max_frame_bytes.load(std::memory_order_acquire), true);
        std::string wire;
        return enc.encode(dump_json_safe(obj), wire) && enqueue_wire(std::move(wire), priority);
    }

    void send_rpc_error(const nlohmann::json& id, int code, const std::string& message)
    {
        (void)enqueue_json(
                {{"jsonrpc", "2.0"}, {"id", id}, {"error", {{"code", code}, {"message", message}}}},
                BAASControlPriority::P0_RPC_RESPONSE);
    }

    void handle_frame(const std::string& payload)
    {
        const bool legacy = (mode.load(std::memory_order_acquire) == BAASControlTransportMode::LEGACY_V1_STDIO);
        if (legacy) {
            const std::string trimmed = trim_ascii_whitespace(payload);
            if (trimmed == "stop" || trimmed == "exit") {
                notify_cancel("stop");
                return;
            }
        }

        nlohmann::json msg;
        try {
            msg = nlohmann::json::parse(payload);
        } catch (const nlohmann::json::exception& err) {
            decode_errors.fetch_add(1, std::memory_order_relaxed);
            if (!legacy) {
                send_rpc_error(nullptr, kJsonRpcParseError, std::string("Parse error: ") + err.what());
            }
            return;
        }

        if (legacy && msg.is_object()) {
            const auto cmd_it = msg.find("cmd");
            if (cmd_it != msg.end() && cmd_it->is_string() &&
                cmd_it->get_ref<const std::string&>() == "stop") {
                notify_cancel("stop");
                return;
            }
        }
        if (!msg.is_object()) {
            decode_errors.fetch_add(1, std::memory_order_relaxed);
            if (!legacy) {
                send_rpc_error(nullptr, kJsonRpcInvalidRequest, "Invalid JSON-RPC request");
            }
            return;
        }

        const auto id_it = msg.find("id");
        const bool has_id = (id_it != msg.end());
        if (has_id && !is_valid_jsonrpc_id(*id_it)) {
            decode_errors.fetch_add(1, std::memory_order_relaxed);
            if (!legacy) {
                send_rpc_error(nullptr, kJsonRpcInvalidRequest, "Invalid JSON-RPC id");
            }
            return;
        }
        static const nlohmann::json kNullJson = nullptr;
        const nlohmann::json& err_id = has_id ? *id_it : kNullJson;

        const auto ver_it = msg.find("jsonrpc");
        const auto method_it = msg.find("method");
        if (ver_it == msg.end() || !ver_it->is_string() ||
            ver_it->get_ref<const std::string&>() != "2.0" ||
            method_it == msg.end() || !method_it->is_string() ||
            method_it->get_ref<const std::string&>().empty()) {
            decode_errors.fetch_add(1, std::memory_order_relaxed);
            if (!legacy) {
                send_rpc_error(err_id, kJsonRpcInvalidRequest, "Invalid JSON-RPC request");
            }
            return;
        }

        static const nlohmann::json kEmptyObj = nlohmann::json::object();
        const auto params_it = msg.find("params");
        if (params_it != msg.end() && !params_it->is_object() &&
            !params_it->is_array() && !params_it->is_null()) {
            decode_errors.fetch_add(1, std::memory_order_relaxed);
            if (!legacy) {
                send_rpc_error(err_id, kJsonRpcInvalidRequest, "Invalid JSON-RPC params");
            }
            return;
        }
        const nlohmann::json& params =
                (params_it != msg.end() && !params_it->is_null()) ? *params_it : kEmptyObj;

        rpc_received.fetch_add(1, std::memory_order_relaxed);
        const std::string& method = method_it->get_ref<const std::string&>();
        BAASControlRpcHandler handler;
        {
            std::lock_guard<std::mutex> lock(handlers_mutex);
            if (const auto it = handlers.find(method); it != handlers.end()) {
                handler = it->second;
            }
        }
        if (!handler) {
            if (has_id) {
                send_rpc_error(*id_it, kJsonRpcMethodNotFound, "Method not found: " + method);
            }
            return;
        }

        BAASControlRpcResult res;
        {
            const ScopedTlsPtr<Impl> rpc_scope(tls_in_rpc_handler, this);
            try {
                res = handler(params);
            } catch (const std::exception& err) {
                res = BAASControlRpcResult::failure(kJsonRpcInternalError, err.what());
            } catch (...) {
                res = BAASControlRpcResult::failure(kJsonRpcInternalError, "Unhandled RPC exception");
            }
        }
        if (!has_id) {
            return;
        }
        if (res.ok) {
            (void)enqueue_json(
                    {{"jsonrpc", "2.0"}, {"id", *id_it}, {"result", std::move(res.result)}},
                    BAASControlPriority::P0_RPC_RESPONSE);
        } else {
            send_rpc_error(*id_it, res.error_code, res.error_message);
        }
    }

    bool write_all_bytes(const std::string& data) noexcept
    {
        std::size_t offset = 0;
        while (offset < data.size()) {
            if (writer_abort.load(std::memory_order_seq_cst)) {
                return false;
            }
#ifdef _WIN32
            if (!host_os::is_valid_win_handle(out_raw)) {
                return false;
            }
            const DWORD chunk = static_cast<DWORD>(std::min<std::size_t>(data.size() - offset, 65536U));
            DWORD written = 0;
            in_blocking_write.store(true, std::memory_order_seq_cst);
            if (writer_abort.load(std::memory_order_seq_cst)) {
                in_blocking_write.store(false, std::memory_order_seq_cst);
                return false;
            }
            const BOOL ok = WriteFile(out_raw, data.data() + offset, chunk, &written, nullptr);
            in_blocking_write.store(false, std::memory_order_seq_cst);
            if (!ok || written == 0) {
                return false;
            }
            offset += static_cast<std::size_t>(written);
#else
            if (out_raw < 0) {
                return false;
            }
            const ssize_t n = ::write(out_raw, data.data() + offset, data.size() - offset);
            if (n > 0) {
                offset += static_cast<std::size_t>(n);
                continue;
            }
            if (n == 0) {
                return false;
            }
            if (errno == EINTR) {
                continue;
            }
            if (errno != EAGAIN && errno != EWOULDBLOCK) {
                return false;
            }
            std::array<pollfd, 2> fds{{{out_raw, POLLOUT, 0}, {writer_wake_read_fd.get(), POLLIN, 0}}};
            const int ready = ::poll(fds.data(), writer_wake_read_fd.valid() ? 2 : 1, -1);
            if (ready < 0) {
                if (errno == EINTR) {
                    continue;
                }
                return false;
            }
            if (writer_abort.load(std::memory_order_acquire) ||
                (writer_wake_read_fd.valid() && (fds[1].revents & (POLLIN | POLLERR | POLLHUP))) ||
                (fds[0].revents & (POLLERR | POLLHUP | POLLNVAL))) {
                return false;
            }
#endif
        }
        return true;
    }

    void reader_loop()
    {
        const ScopedTlsPtr<Impl> scope(tls_reader_owner, this);
        BAASNdjsonLineFramer framer(max_frame_bytes.load(std::memory_order_acquire), true);
        std::vector<char> chunk(kReadChunkBytes);
        bool reached_eof = false;

        while (!stop_requested.load(std::memory_order_seq_cst)) {
            std::size_t bytes_read = 0;
#ifdef _WIN32
            if (!host_os::is_valid_win_handle(in_raw)) {
                break;
            }
            DWORD got = 0;
            in_blocking_read.store(true, std::memory_order_seq_cst);
            if (stop_requested.load(std::memory_order_seq_cst)) {
                in_blocking_read.store(false, std::memory_order_seq_cst);
                break;
            }
            const BOOL ok = ReadFile(in_raw, chunk.data(), static_cast<DWORD>(chunk.size()), &got, nullptr);
            in_blocking_read.store(false, std::memory_order_seq_cst);
            if (!ok || got == 0) {
                reached_eof = true;
                break;
            }
            bytes_read = static_cast<std::size_t>(got);
#else
            if (in_raw < 0) {
                break;
            }
            std::array<pollfd, 2> fds{{{in_raw, POLLIN, 0}, {wake_read_fd.get(), POLLIN, 0}}};
            const int ready = ::poll(fds.data(), wake_read_fd.valid() ? 2 : 1, -1);
            if (ready < 0) {
                if (errno == EINTR) {
                    continue;
                }
                reached_eof = true;
                break;
            }
            if (wake_read_fd.valid() && (fds[1].revents & (POLLIN | POLLERR | POLLHUP))) {
                break;
            }
            if (fds[0].revents & (POLLERR | POLLNVAL)) {
                reached_eof = true;
                break;
            }
            if (!(fds[0].revents & (POLLIN | POLLHUP))) {
                continue;
            }
            const ssize_t got = ::read(in_raw, chunk.data(), chunk.size());
            if (got < 0) {
                if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) {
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
#endif
            framer.append(chunk.data(), bytes_read);
            while (!stop_requested.load(std::memory_order_acquire)) {
                const std::size_t before = framer.buffered_bytes();
                BAASFrameDecodeResult dec = framer.try_decode();
                if (dec.status == BAASFrameDecodeStatus::NEED_MORE_DATA) {
                    break;
                }
                if (dec.status == BAASFrameDecodeStatus::FRAME_READY) {
                    handle_frame(dec.payload);
                    continue;
                }
                decode_errors.fetch_add(1, std::memory_order_relaxed);
                BAAS_LOG_WARN(kControlLog, "control.frame_decode_error", "error", dec.error_message);
                if (mode.load(std::memory_order_acquire) != BAASControlTransportMode::LEGACY_V1_STDIO) {
                    send_rpc_error(nullptr, kJsonRpcInvalidRequest, dec.error_message);
                }
                if (framer.buffered_bytes() >= before && before > 0) {
                    framer.reset();
                    break;
                }
            }
        }

        if (reached_eof && cancel_on_pipe_eof && in_is_pipe &&
            !stop_requested.load(std::memory_order_acquire)) {
            notify_cancel("pipe_eof");
        }
        {
            std::lock_guard<std::mutex> lock(state_mutex);
            reader_exited = true;
        }
        reader_cv.notify_all();
    }

    void writer_loop()
    {
        const ScopedTlsPtr<Impl> scope(tls_writer_owner, this);
        for (;;) {
            std::string wire;
            BAASControlPriority chosen = BAASControlPriority::P1_EVENT;
            {
                std::unique_lock<std::mutex> lock(write_mutex);
                write_cv.wait(lock, [this]() {
                    return writer_stopping || !p0_lane.queue.empty() || !terminal_lane.queue.empty() ||
                           !p1_lane.queue.empty() || p2_latest.has_value();
                });
                const bool empty = p0_lane.queue.empty() && terminal_lane.queue.empty() &&
                                   p1_lane.queue.empty() && !p2_latest.has_value();
                if (writer_stopping && (!drain_on_stop || empty)) {
                    break;
                }
                if (!p0_lane.queue.empty()) {
                    auto f = p0_lane.pop();
                    wire = std::move(f.wire);
                    chosen = f.stat_priority;
                } else if (!terminal_lane.queue.empty() &&
                           (p1_lane.queue.empty() ||
                            terminal_lane.queue.front().enqueue_seq < p1_lane.queue.front().enqueue_seq)) {
                    auto f = terminal_lane.pop();
                    wire = std::move(f.wire);
                    chosen = f.stat_priority;
                } else if (!p1_lane.queue.empty()) {
                    auto f = p1_lane.pop();
                    wire = std::move(f.wire);
                    chosen = f.stat_priority;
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
            if (chosen == BAASControlPriority::P0_RPC_RESPONSE) {
                p0_sent.fetch_add(1, std::memory_order_relaxed);
            } else if (chosen == BAASControlPriority::P2_SNAPSHOT) {
                p2_sent.fetch_add(1, std::memory_order_relaxed);
            } else {
                p1_sent.fetch_add(1, std::memory_order_relaxed);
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
        exposed_in_handle.store(-1, std::memory_order_release);
        exposed_out_handle.store(-1, std::memory_order_release);
#ifdef _WIN32
        owned_in.reset();
        owned_out.reset();
        in_raw = INVALID_HANDLE_VALUE;
        out_raw = INVALID_HANDLE_VALUE;
#else
        if (out_nonblock_applied && out_raw >= 0 && saved_out_flags >= 0) {
            (void)::fcntl(out_raw, F_SETFL, saved_out_flags);
        }
        out_nonblock_applied = false;
        saved_out_flags = -1;
        wake_read_fd.reset();
        wake_write_fd.reset();
        writer_wake_read_fd.reset();
        writer_wake_write_fd.reset();
        owned_in.reset();
        owned_out.reset();
        in_raw = -1;
        out_raw = -1;
#endif
    }

    void stop_locked(bool drain_outbound) noexcept
    {
        stop_requested.store(true, std::memory_order_seq_cst);
        if (reader_thread.joinable()) {
#ifdef _WIN32
            cancel_win32_thread_io(in_raw, reader_thread, in_blocking_read, state_mutex, reader_cv, reader_exited);
#else
            host_os::notify_posix_pipe(wake_write_fd.get());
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
                writer_abort.store(true, std::memory_order_seq_cst);
#ifndef _WIN32
                host_os::notify_posix_pipe(writer_wake_write_fd.get());
#endif
            }
            write_cv.notify_all();
            bool exited = false;
            if (drain_outbound) {
                std::unique_lock<std::mutex> lock(state_mutex);
                exited = writer_cv.wait_for(
                        lock,
                        std::chrono::milliseconds(2000),
                        [this]() { return writer_exited; });
            }
            if (!exited) {
                writer_abort.store(true, std::memory_order_seq_cst);
#ifdef _WIN32
                cancel_win32_thread_io(out_raw, writer_thread, in_blocking_write, state_mutex, writer_cv, writer_exited);
#else
                host_os::notify_posix_pipe(writer_wake_write_fd.get());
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
thread_local BAASControlChannel::Impl* BAASControlChannel::Impl::tls_in_rpc_handler = nullptr;

BAASControlChannel::BAASControlChannel() : impl_(std::make_unique<Impl>())
{
    impl_->register_builtin_handlers();
}

BAASControlChannel::~BAASControlChannel() noexcept { stop(true); }

void BAASControlChannel::start(BAASControlChannelConfig config)
{
    std::lock_guard<std::mutex> life_lock(impl_->lifecycle_mutex);
    if (impl_->running.load(std::memory_order_acquire) ||
        impl_->reader_thread.joinable() || impl_->writer_thread.joinable()) {
        impl_->stop_locked(true);
    }

    impl_->mode.store(config.mode, std::memory_order_release);
    impl_->cancel_on_pipe_eof = config.cancel_on_pipe_eof;
    impl_->in_is_pipe = false;
    impl_->role = config.role.empty() ? std::string("app") : std::move(config.role);
    impl_->max_p0_queue = config.max_p0_queue == 0 ? 256U : config.max_p0_queue;
    impl_->max_p1_queue = config.max_p1_queue == 0 ? 2048U : config.max_p1_queue;
    impl_->max_queue_bytes = config.max_queue_bytes == 0 ? (32U * 1024U * 1024U) : config.max_queue_bytes;
    impl_->max_frame_bytes.store(
            config.max_frame_bytes == 0 ? BAASNdjsonLineFramer::DEFAULT_MAX_FRAME_BYTES : config.max_frame_bytes,
            std::memory_order_release);
    impl_->control_token = std::move(config.control_token);
    impl_->on_shutdown_requested = std::move(config.on_shutdown_requested);
    impl_->stop_requested.store(false, std::memory_order_release);
    impl_->writer_abort.store(false, std::memory_order_release);
    impl_->write_broken.store(false, std::memory_order_release);

    impl_->p0_sent.store(0, std::memory_order_relaxed);
    impl_->p1_sent.store(0, std::memory_order_relaxed);
    impl_->p2_sent.store(0, std::memory_order_relaxed);
    impl_->p0_dropped.store(0, std::memory_order_relaxed);
    impl_->p1_dropped.store(0, std::memory_order_relaxed);
    impl_->p2_coalesced.store(0, std::memory_order_relaxed);
    impl_->rpc_received.store(0, std::memory_order_relaxed);
    impl_->decode_errors.store(0, std::memory_order_relaxed);

    {
        std::lock_guard<std::mutex> lock(impl_->write_mutex);
        impl_->writer_stopping = false;
        impl_->drain_on_stop = true;
        impl_->next_enqueue_seq = 0;
        impl_->p0_lane.clear();
        impl_->terminal_lane.clear();
        impl_->p1_lane.clear();
        impl_->p2_latest.reset();
    }

#ifdef _WIN32
    if (config.mode == BAASControlTransportMode::INHERITED_HANDLES) {
        const HANDLE in_h = reinterpret_cast<HANDLE>(config.in_handle);
        const HANDLE out_h = reinterpret_cast<HANDLE>(config.out_handle);
        if (!host_os::is_valid_win_handle(in_h) || !host_os::is_valid_win_handle(out_h)) {
            throw ValueError("INHERITED_HANDLES requires valid in_handle and out_handle");
        }
        if (!SetHandleInformation(in_h, HANDLE_FLAG_INHERIT, 0) ||
            !SetHandleInformation(out_h, HANDLE_FLAG_INHERIT, 0)) {
            throw RuntimeError("Failed to strip inheritability from control channel handles");
        }
        impl_->in_raw = in_h;
        impl_->out_raw = out_h;
        if (config.take_handle_ownership) {
            impl_->owned_in = host_os::adopt_win_handle(in_h);
            if (out_h != in_h) {
                impl_->owned_out = host_os::adopt_win_handle(out_h);
            }
        }
    } else {
        const HANDLE raw_in = config.in_handle >= 0 ? reinterpret_cast<HANDLE>(config.in_handle) : GetStdHandle(STD_INPUT_HANDLE);
        const HANDLE raw_out = config.out_handle >= 0 ? reinterpret_cast<HANDLE>(config.out_handle) : GetStdHandle(STD_OUTPUT_HANDLE);
        host_os::ScopedHandle caller_in = (config.take_handle_ownership && config.in_handle >= 0)
                                                  ? host_os::adopt_win_handle(raw_in)
                                                  : host_os::ScopedHandle(nullptr);
        host_os::ScopedHandle caller_out = (config.take_handle_ownership && config.out_handle >= 0 && raw_out != raw_in)
                                                   ? host_os::adopt_win_handle(raw_out)
                                                   : host_os::ScopedHandle(nullptr);
        impl_->owned_in = host_os::duplicate_non_inheritable(raw_in);
        impl_->owned_out = host_os::duplicate_non_inheritable(raw_out);
        impl_->in_raw = impl_->owned_in ? impl_->owned_in.get() : INVALID_HANDLE_VALUE;
        impl_->out_raw = impl_->owned_out ? impl_->owned_out.get() : INVALID_HANDLE_VALUE;
        if (config.mode != BAASControlTransportMode::LEGACY_V1_STDIO && (!impl_->owned_in || !impl_->owned_out)) {
            impl_->close_handles();
            throw RuntimeError("Failed to duplicate stdio handles for control channel");
        }
        if (config.mode == BAASControlTransportMode::GUARDED_STDIO) {
            redirect_guarded_stdio_win(config.out_handle < 0, config.in_handle < 0);
        }
    }
    impl_->in_is_pipe = host_os::is_valid_win_handle(impl_->in_raw) && (GetFileType(impl_->in_raw) == FILE_TYPE_PIPE);
    impl_->exposed_in_handle.store(host_os::is_valid_win_handle(impl_->in_raw)
                                           ? reinterpret_cast<std::intptr_t>(impl_->in_raw) : -1,
                                   std::memory_order_release);
    impl_->exposed_out_handle.store(host_os::is_valid_win_handle(impl_->out_raw)
                                            ? reinterpret_cast<std::intptr_t>(impl_->out_raw) : -1,
                                    std::memory_order_release);
#else
    (void)std::signal(SIGPIPE, SIG_IGN);
    if (!host_os::create_nonblocking_cloexec_pipe(impl_->wake_read_fd, impl_->wake_write_fd) ||
        !host_os::create_nonblocking_cloexec_pipe(impl_->writer_wake_read_fd, impl_->writer_wake_write_fd)) {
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
        if (::fcntl(in_fd, F_SETFD, FD_CLOEXEC) != 0 || ::fcntl(out_fd, F_SETFD, FD_CLOEXEC) != 0) {
            impl_->close_handles();
            throw RuntimeError("Failed to set FD_CLOEXEC on control channel descriptors");
        }
        impl_->in_raw = in_fd;
        impl_->out_raw = out_fd;
        if (config.take_handle_ownership) {
            impl_->owned_in.reset(in_fd);
            if (out_fd != in_fd) {
                impl_->owned_out.reset(out_fd);
            }
        }
    } else {
        const int src_in = config.in_handle >= 0 ? static_cast<int>(config.in_handle) : STDIN_FILENO;
        const int src_out = config.out_handle >= 0 ? static_cast<int>(config.out_handle) : STDOUT_FILENO;
        host_os::ScopedFd caller_in((config.take_handle_ownership && config.in_handle >= 0) ? src_in : -1);
        host_os::ScopedFd caller_out(
                (config.take_handle_ownership && config.out_handle >= 0 && src_out != src_in) ? src_out : -1);
        impl_->owned_in.reset(::fcntl(src_in, F_DUPFD_CLOEXEC, 3));
        impl_->owned_out.reset(::fcntl(src_out, F_DUPFD_CLOEXEC, 3));
        impl_->in_raw = impl_->owned_in.get();
        impl_->out_raw = impl_->owned_out.get();
        if (config.mode != BAASControlTransportMode::LEGACY_V1_STDIO &&
            (!impl_->owned_in.valid() || !impl_->owned_out.valid())) {
            impl_->close_handles();
            throw RuntimeError("Failed to duplicate stdio descriptors for control channel");
        }
        if (config.mode == BAASControlTransportMode::GUARDED_STDIO) {
            if (config.out_handle < 0) {
                std::fflush(stdout);
                (void)::dup2(STDERR_FILENO, STDOUT_FILENO);
            }
            if (config.in_handle < 0) {
                if (const host_os::ScopedFd nul(::open("/dev/null", O_RDONLY | O_CLOEXEC)); nul.valid()) {
                    (void)::dup2(nul.get(), STDIN_FILENO);
                    (void)::fcntl(STDIN_FILENO, F_SETFD, FD_CLOEXEC);
                }
            }
        }
    }
    if (impl_->in_raw >= 0) {
        struct stat st{};
        impl_->in_is_pipe = (::fstat(impl_->in_raw, &st) == 0 && S_ISFIFO(st.st_mode));
    }
    if (impl_->out_raw >= 0 && config.mode != BAASControlTransportMode::LEGACY_V1_STDIO) {
        struct stat ost{};
        if (::fstat(impl_->out_raw, &ost) == 0 && (S_ISFIFO(ost.st_mode) || S_ISSOCK(ost.st_mode))) {
            const int flags = ::fcntl(impl_->out_raw, F_GETFL, 0);
            if (flags >= 0 && (flags & O_NONBLOCK) == 0 && ::fcntl(impl_->out_raw, F_SETFL, flags | O_NONBLOCK) == 0) {
                impl_->saved_out_flags = flags;
                impl_->out_nonblock_applied = true;
            }
        }
    }
    impl_->exposed_in_handle.store(static_cast<std::intptr_t>(impl_->in_raw), std::memory_order_release);
    impl_->exposed_out_handle.store(static_cast<std::intptr_t>(impl_->out_raw), std::memory_order_release);
#endif

    {
        std::lock_guard<std::mutex> lock(impl_->state_mutex);
        impl_->reader_exited = false;
        impl_->writer_exited = false;
    }
    impl_->running.store(true, std::memory_order_release);
    try {
        Impl* raw = impl_.get();
        impl_->writer_thread = std::thread([raw]() { raw->writer_loop(); });
        impl_->reader_thread = std::thread([raw]() { raw->reader_loop(); });
    } catch (...) {
        impl_->stop_locked(false);
        throw;
    }
}

void BAASControlChannel::stop(bool drain_outbound) noexcept
{
    impl_->stop_requested.store(true, std::memory_order_seq_cst);
    if (Impl::tls_reader_owner == impl_.get() || Impl::tls_writer_owner == impl_.get()) {
        return;
    }
    std::lock_guard<std::mutex> life_lock(impl_->lifecycle_mutex);
    impl_->stop_locked(drain_outbound);
}

bool BAASControlChannel::is_running() const noexcept { return impl_->running.load(std::memory_order_acquire); }

BAASControlTransportMode BAASControlChannel::transport_mode() const noexcept
{
    return impl_->mode.load(std::memory_order_acquire);
}

void BAASControlChannel::register_method(std::string method, BAASControlRpcHandler handler)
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
    const BAASControlPriority effective =
            (priority == BAASControlPriority::P1_EVENT && is_terminal_lifecycle_event(method, params))
                    ? BAASControlPriority::P1_TERMINAL
                    : priority;
    return impl_->enqueue_json({{"jsonrpc", "2.0"}, {"method", method}, {"params", params}}, effective);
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
    return impl_->exposed_in_handle.load(std::memory_order_acquire);
}

std::intptr_t BAASControlChannel::native_out_handle() const noexcept
{
    return impl_->exposed_out_handle.load(std::memory_order_acquire);
}

std::string_view BAASControlChannel::transport_mode_name(BAASControlTransportMode mode) noexcept
{
    switch (mode) {
        case BAASControlTransportMode::INHERITED_HANDLES: return "inherited_handles";
        case BAASControlTransportMode::GUARDED_STDIO: return "guarded_stdio";
        case BAASControlTransportMode::LEGACY_V1_STDIO: return "legacy_v1_stdio";
    }
    return "unknown";
}

BAAS_NAMESPACE_END
