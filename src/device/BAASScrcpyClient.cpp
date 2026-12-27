#include "device/BAASScrcpyClient.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <format>
#include <limits>
#include <utility>

#if UNIX_LIKE_PLATFORM
#include <poll.h>
#endif

#include "BAASGlobals.h"
#include "device/utils.h"
#include "log/BAASModuleLogger.h"
#include "utils/BAASStringUtil.h"
#include "utils/BAASTextUtil.h"

BAAS_NAMESPACE_BEGIN

namespace {

const auto kLog = baas_get_logger("device.scrcpy");

bool is_transient_recv_error(int& out_err) noexcept
{
#ifdef _WIN32
    out_err = WSAGetLastError();
    return out_err == WSAEWOULDBLOCK || out_err == WSAEINTR;
#elif UNIX_LIKE_PLATFORM
    out_err = errno;
    return out_err == EAGAIN || out_err == EWOULDBLOCK || out_err == EINTR;
#else
    out_err = 0;
    return false;
#endif
}

void wait_video_readable(
        BAASSocket_t sock,
        int timeout_ms
) noexcept
{
    if (sock == INVALID_SOCKET || timeout_ms <= 0) {
        return;
    }
#ifdef _WIN32
    fd_set read_fds;
    FD_ZERO(&read_fds);
    FD_SET(sock, &read_fds);
    timeval tv{};
    tv.tv_sec = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;
    (void)select(0, &read_fds, nullptr, nullptr, &tv);
#elif UNIX_LIKE_PLATFORM
    pollfd pfd{};
    pfd.fd = sock;
    pfd.events = POLLIN;
    (void)poll(&pfd, 1, timeout_ms);
#endif
}

void shutdown_socket_both(BAASSocket_t sock) noexcept
{
    if (sock == INVALID_SOCKET) {
        return;
    }
#ifdef _WIN32
    (void)::shutdown(sock, SD_BOTH);
#elif UNIX_LIKE_PLATFORM
    (void)::shutdown(sock, SHUT_RDWR);
#endif
}

bool set_socket_recv_timeout_ms(
        BAASSocket_t sock,
        int timeout_ms
) noexcept
{
    if (sock == INVALID_SOCKET) {
        return false;
    }
    const int clamped = timeout_ms > 0 ? timeout_ms : 1;
#ifdef _WIN32
    const DWORD tv = static_cast<DWORD>(clamped);
    return setsockopt(
            sock,
            SOL_SOCKET,
            SO_RCVTIMEO,
            reinterpret_cast<const char*>(&tv),
            sizeof(tv)
    ) == 0;
#elif UNIX_LIKE_PLATFORM
    struct timeval tv{};
    tv.tv_sec = clamped / 1000;
    tv.tv_usec = (clamped % 1000) * 1000;
    return setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) == 0;
#else
    (void)clamped;
    return false;
#endif
}

bool is_eintr_error() noexcept
{
#ifdef _WIN32
    return WSAGetLastError() == WSAEINTR;
#elif UNIX_LIKE_PLATFORM
    return errno == EINTR;
#else
    return false;
#endif
}

bool send_all_bytes(
        BAASSocket_t sock,
        const char* data,
        std::size_t length
) noexcept
{
    if (sock == INVALID_SOCKET) {
        return false;
    }
    constexpr std::size_t kMaxChunk = static_cast<std::size_t>((std::numeric_limits<int>::max)());
    std::size_t total_sent = 0;
    while (total_sent < length) {
        const int chunk = static_cast<int>((std::min)(length - total_sent, kMaxChunk));
        const int sent = send(sock, data + total_sent, chunk, 0);
        if (sent < 0) {
            if (is_eintr_error()) {
                continue;
            }
            return false;
        }
        if (sent == 0) {
            return false;
        }
        total_sent += static_cast<std::size_t>(sent);
    }
    return true;
}

bool recv_exact_bounded(
        BAASSocket_t sock,
        char* dst,
        std::size_t length,
        const std::atomic<bool>& stopping,
        std::chrono::steady_clock::time_point deadline
) noexcept
{
    if (sock == INVALID_SOCKET) {
        return false;
    }
    std::size_t received = 0;
    while (received < length) {
        if (stopping.load(std::memory_order_acquire) ||
            std::chrono::steady_clock::now() >= deadline) {
            return false;
        }
        const int chunk = static_cast<int>(length - received);
        const int n = recv(sock, dst + received, chunk, 0);
        if (n == 0) {
            return false;
        }
        if (n < 0) {
            if (is_eintr_error() && !stopping.load(std::memory_order_acquire)) {
                continue;
            }
            return false;
        }
        received += static_cast<std::size_t>(n);
    }
    return true;
}

} // namespace

std::mutex BAASScrcpyClient::clients_mutex;
std::map<std::string, std::weak_ptr<BAASScrcpyClient>> BAASScrcpyClient::clients;

BAASScrcpyClient::BAASScrcpyClient(
        PassKey,
        BAASConnection* conn
)
    : connection(conn),
      client_serial_(conn != nullptr ? conn->get_serial() : std::string())
{
}

BAASScrcpyClient::BAASScrcpyClient(
        PassKey,
        BAASSocket_t video_socket,
        BAASSocket_t control_socket,
        std::string serial
)
    : videoSocket(video_socket),
      controlSocket(control_socket),
      client_serial_(std::move(serial))
{
}

BAASScrcpyClient::~BAASScrcpyClient()
{
    try {
        stop();
    } catch (...) {
    }
    if (!client_serial_.empty()) {
        std::lock_guard<std::mutex> lock(clients_mutex);
        auto it = clients.find(client_serial_);
        if (it != clients.end() && it->second.expired()) {
            clients.erase(it);
        }
    }
}

long long BAASScrcpyClient::get_last_frame_arrive_time()
{
    std::lock_guard<std::mutex> lock(frame_mutex);
    return last_frame_arrive_time;
}

void BAASScrcpyClient::set_last_frame_arrive_time()
{
    {
        std::lock_guard<std::mutex> lock(frame_mutex);
        last_frame_arrive_time = BAASChronoUtil::monotonic_ms();
    }
    frame_cv_.notify_all();
}

std::pair<std::uint16_t, std::uint16_t> BAASScrcpyClient::get_resolution()
{
    std::lock_guard<std::mutex> lock(resolution_mutex);
    return resolution;
}

std::uint16_t BAASScrcpyClient::get_resolution_x()
{
    std::lock_guard<std::mutex> lock(resolution_mutex);
    return resolution.first;
}

std::uint16_t BAASScrcpyClient::get_resolution_y()
{
    std::lock_guard<std::mutex> lock(resolution_mutex);
    return resolution.second;
}

bool BAASScrcpyClient::get_alive()
{
    return alive.load(std::memory_order_acquire);
}

void BAASScrcpyClient::set_alive(bool state)
{
    {
        std::lock_guard<std::mutex> lock(frame_mutex);
        alive.store(state, std::memory_order_release);
    }
    if (!state) {
        frame_cv_.notify_all();
    }
}

void BAASScrcpyClient::set_resolution(
        std::uint16_t width,
        std::uint16_t height
)
{
    std::lock_guard<std::mutex> lock(resolution_mutex);
    resolution = {width, height};
}

void BAASScrcpyClient::control_socket_send_locked(const std::string& msg)
{
    if (msg.empty()) {
        return;
    }
    BAASSocket_t sock = INVALID_SOCKET;
    {
        std::lock_guard<std::mutex> fd_lock(control_fd_mutex_);
        sock = controlSocket;
    }
    if (sock != INVALID_SOCKET) {
        (void)send_all_bytes(sock, msg.data(), msg.size());
    }
}

void BAASScrcpyClient::control_socket_send(const std::string& msg)
{
    std::lock_guard<std::mutex> lock(control_socket_mutex);
    control_socket_send_locked(msg);
}

bool BAASScrcpyClient::ffmpeg_init()
{
    ffmpeg_release_resource();
    codec = avcodec_find_decoder(AV_CODEC_ID_H264);
    if (codec == nullptr) {
        throw ScrcpyError("H264 decoder not found in FFmpeg.");
    }
    parser = av_parser_init(codec->id);
    codecContext = avcodec_alloc_context3(codec);
    packet = av_packet_alloc();
    frame = av_frame_alloc();
    if (parser == nullptr || codecContext == nullptr || packet == nullptr || frame == nullptr) {
        ffmpeg_release_resource();
        throw ScrcpyError("Failed to allocate FFmpeg decoder resources.");
    }
    if (avcodec_open2(codecContext, codec, nullptr) < 0) {
        ffmpeg_release_resource();
        throw ScrcpyError("avcodec_open2 failed for H264 decoder.");
    }
    return true;
}

bool BAASScrcpyClient::ffmpeg_release_resource() noexcept
{
    if (sws_ctx_ != nullptr) {
        sws_freeContext(sws_ctx_);
        sws_ctx_ = nullptr;
        sws_width_ = 0;
        sws_height_ = 0;
        sws_format_ = -1;
    }
    if (parser != nullptr) {
        av_parser_close(parser);
        parser = nullptr;
    }
    if (codecContext != nullptr) {
        avcodec_free_context(&codecContext);
        codecContext = nullptr;
    }
    if (packet != nullptr) {
        av_packet_free(&packet);
        packet = nullptr;
    }
    if (frame != nullptr) {
        av_frame_free(&frame);
        frame = nullptr;
    }
    return true;
}

bool BAASScrcpyClient::deploy_server()
{
    if (connection == nullptr) {
        BAAS_LOG_ERROR(kLog, "scrcpy.null_connection");
        return false;
    }
    try {
        connection->adb_push(
                BAASTextUtil::path_to_utf8(scrcpyJarPath),
                BAASTextUtil::path_to_utf8(scrcpyJar_REMOTE_DIR)
        );
    } catch (const AdbError& e) {
        BAAS_LOG_ERROR(kLog, "scrcpy.push_server_failed", "error", e.what());
        return false;
    }

    const std::vector<std::string> cmd = {
            "CLASSPATH=/data/local/tmp/" + scrcpyJarName,
            "app_process",
            "/",
            "com.genymobile.scrcpy.Server",
            "2.4",
            "log_level=info",
            std::format("max_size={}", maxWidth),
            std::format("max_fps={}", maxFPS),
            std::format("video_bit_rate={}", bitrate),
            "video_encoder=OMX.google.h264.encoder",
            "video_codec=h264",
            "tunnel_forward=true",
            "send_frame_meta=false",
            "control=true",
            "audio=false",
            "show_touches=false",
            "stay_awake=false",
            "power_off_on_close=false",
            "clipboard_autosync=false"
    };

    try {
        BAAS_LOG_INFO(kLog, "scrcpy.create_server_stream");
        serverStream = device->shellStream(cmd, 3000.0);
        const std::string ret = serverStream->readFully(10);
        BAAS_LOG_INFO(kLog, "scrcpy.server_response", "response", ret);
        if (ret.find("Aborted") != std::string::npos) {
            throw ScrcpyError("Aborted");
        }
        if (ret.find("[server] E") != std::string::npos) {
            std::string ret_err;
            serverStream->readUntilClose(ret_err);
            BAAS_LOG_ERROR(kLog, "scrcpy.server_error", "response", ret, "detail", ret_err);
            if (ret.find("match the client") != std::string::npos) {
                throw ScrcpyError("Server version does not match the client.");
            }
            throw ScrcpyError("Unknown Server Error");
        }
    } catch (const AdbError& e) {
        BAAS_LOG_ERROR(kLog, "scrcpy.start_server_failed", "error", e.what());
        return false;
    }
    return true;
}

bool BAASScrcpyClient::init_socket()
{
    std::unique_ptr<BAASAdbConnection> video_stream;
    BAAS_LOG_INFO(kLog, "scrcpy.create_video_stream");
    for (int i = 1; i <= 30; ++i) {
        try {
            video_stream = device->createConnection(Network::LOCAL_ABSTRACT, "scrcpy");
            break;
        } catch (const AdbError& e) {
            video_stream.reset();
            BAAS_LOG_DEBUG(kLog, "scrcpy.video_connect_retry", "attempt", i, "error", e.what());
            BAASChronoUtil::sleepMS(100);
        }
    }
    if (!video_stream) {
        BAAS_LOG_ERROR(kLog, "scrcpy.video_connect_failed", "attempts", 30);
        throw ScrcpyError("Server Connect Error");
    }

    std::string buffer = video_stream->readFully(1);
    if (buffer.size() != 1 || buffer[0] != 0) {
        BAAS_LOG_ERROR(kLog, "scrcpy.invalid_handshake");
        return false;
    }

    BAAS_LOG_INFO(kLog, "scrcpy.create_control_stream");
    std::unique_ptr<BAASAdbConnection> control_stream =
            device->createConnection(Network::LOCAL_ABSTRACT, "scrcpy");
    device.reset();

    buffer = video_stream->readFully(64);
    BAAS_LOG_INFO(kLog, "scrcpy.device_name", "name", buffer);
    buffer = video_stream->readFully(4);
    if (buffer.size() < 4) {
        BAAS_LOG_ERROR(kLog, "scrcpy.invalid_resolution_header", "bytes", buffer.size());
        return false;
    }
    set_resolution(
            static_cast<std::uint16_t>(BAASStringUtil::unsignedBinary2int(buffer.substr(0, 2), 2)),
            static_cast<std::uint16_t>(BAASStringUtil::unsignedBinary2int(buffer.substr(2, 2), 2))
    );
    const auto resol = get_resolution();
    BAAS_LOG_INFO(kLog, "scrcpy.resolution", "width", resol.first, "height", resol.second);

    if (!set_nonblocking(video_stream->getConnection(), true)) {
        BAAS_LOG_ERROR(kLog, "scrcpy.video_nonblocking_failed", "serial", client_serial_);
        return false;
    }

    {
        std::lock_guard<std::mutex> video_lock(video_socket_mutex_);
        videoSocket = video_stream->releaseSocket();
    }
    {
        std::lock_guard<std::mutex> ctrl_lock(control_socket_mutex);
        std::lock_guard<std::mutex> fd_lock(control_fd_mutex_);
        controlSocket = control_stream->releaseSocket();
    }
    return true;
}

bool BAASScrcpyClient::screenshot_loop()
{
    try {
        ffmpeg_init();
        while (get_alive()) {
            char* rawH264 = ret_buffer_.data();
            int dataSize = -1;
            int recv_err = 0;
            bool transient = false;
            bool invalid_sock = false;
            {
                std::lock_guard<std::mutex> sock_lock(video_socket_mutex_);
                if (videoSocket == INVALID_SOCKET) {
                    invalid_sock = true;
                } else if (get_alive()) {
                    dataSize = recv(videoSocket, rawH264, static_cast<int>(kRecvPayloadCap), 0);
                    if (dataSize < 0) {
                        transient = is_transient_recv_error(recv_err);
                        if (transient && get_alive()) {
                            wait_video_readable(videoSocket, 5);
                        }
                    }
                }
            }
            if (invalid_sock) {
                if (get_alive()) {
                    BAAS_LOG_ERROR(kLog, "scrcpy.invalid_video_socket", "serial", client_serial_);
                }
                set_alive(false);
                break;
            }
            if (!get_alive()) {
                break;
            }
            if (dataSize == 0) {
                // Server closed the video stream (EOF): stop loop and wake all frame waiters.
                BAAS_LOG_WARN(kLog, "scrcpy.video_eof", "serial", client_serial_);
                set_alive(false);
                break;
            }
            if (dataSize < 0) {
                if (transient) {
                    continue;
                }
                BAAS_LOG_ERROR(
                        kLog,
                        "scrcpy.video_recv_error",
                        "serial",
                        client_serial_,
                        "error_code",
                        recv_err
                );
                set_alive(false);
                break;
            }

            // Guarantee trailing AV_INPUT_BUFFER_PADDING_SIZE zeroed bytes for FFmpeg bitstream reader.
            std::memset(rawH264 + dataSize, 0, AV_INPUT_BUFFER_PADDING_SIZE);

            int zero_parse_streak = 0;
            while (dataSize > 0 && get_alive()) {
                if (packet == nullptr || frame == nullptr) {
                    ffmpeg_release_resource();
                    throw ScrcpyError("Cannot allocate packet or frame");
                }
                packet->data = nullptr;
                packet->size = 0;
                const int parsed = av_parser_parse2(
                        parser,
                        codecContext,
                        &packet->data,
                        &packet->size,
                        reinterpret_cast<const std::uint8_t*>(rawH264),
                        dataSize,
                        AV_NOPTS_VALUE,
                        AV_NOPTS_VALUE,
                        0
                );
                if (parsed < 0 || (parsed == 0 && packet->size == 0)) {
                    break;
                }
                if (parsed == 0) {
                    if (++zero_parse_streak > 4) {
                        break;
                    }
                } else {
                    zero_parse_streak = 0;
                }
                dataSize -= parsed;
                rawH264 += parsed;
                if (packet->size == 0) {
                    continue;
                }
                if (avcodec_send_packet(codecContext, packet) != 0) {
                    continue;
                }
                while (avcodec_receive_frame(codecContext, frame) == 0) {
                    const int width = frame->width;
                    const int height = frame->height;
                    if (width <= 0 || height <= 0 || frame->format < 0 ||
                        width > 65535 || height > 65535) {
                        BAAS_LOG_WARN(
                                kLog,
                                "scrcpy.invalid_decoded_frame",
                                "width",
                                width,
                                "height",
                                height,
                                "format",
                                frame->format
                        );
                        continue;
                    }

                    const auto resol = get_resolution();
                    if (static_cast<std::uint16_t>(width) != resol.first ||
                        static_cast<std::uint16_t>(height) != resol.second) {
                        BAAS_LOG_INFO(
                                kLog,
                                "scrcpy.resolution_changed",
                                "old_w",
                                resol.first,
                                "old_h",
                                resol.second,
                                "new_w",
                                width,
                                "new_h",
                                height
                        );
                        set_resolution(static_cast<std::uint16_t>(width), static_cast<std::uint16_t>(height));
                    }

                    if (sws_ctx_ == nullptr ||
                        sws_width_ != width ||
                        sws_height_ != height ||
                        sws_format_ != frame->format) {
                        if (sws_ctx_ != nullptr) {
                            sws_freeContext(sws_ctx_);
                            sws_ctx_ = nullptr;
                        }
                        sws_ctx_ = sws_getContext(
                                width,
                                height,
                                static_cast<AVPixelFormat>(frame->format),
                                width,
                                height,
                                AV_PIX_FMT_BGR24,
                                SWS_FAST_BILINEAR,
                                nullptr,
                                nullptr,
                                nullptr
                        );
                        if (sws_ctx_ == nullptr) {
                            throw ScrcpyError("Cannot create SwsContext");
                        }
                        sws_width_ = width;
                        sws_height_ = height;
                        sws_format_ = frame->format;
                    }

                    cv::Mat slot = frame_pool_.acquire(height, width, CV_8UC3);
                    if (slot.empty() || slot.data == nullptr) {
                        BAAS_LOG_WARN(kLog, "scrcpy.empty_frame_slot", "width", width, "height", height);
                        continue;
                    }
                    int cv_line_size[1] = {static_cast<int>(slot.step1())};
                    sws_scale(
                            sws_ctx_,
                            frame->data,
                            frame->linesize,
                            0,
                            height,
                            &slot.data,
                            cv_line_size
                    );
                    auto published = frame_pool_.publish(std::move(slot));
                    {
                        std::lock_guard<std::mutex> frame_lock(frame_mutex);
                        latest_frame_owner_ = std::move(published);
                        last_frame_arrive_time = BAASChronoUtil::monotonic_ms();
                    }
                    frame_cv_.notify_all();
                }
            }
        }
        ffmpeg_release_resource();
        set_alive(false);
    } catch (const std::exception& e) {
        ffmpeg_release_resource();
        set_alive(false);
        BAAS_LOG_ERROR(kLog, "scrcpy.loop_error", "error", e.what());
        return false;
    } catch (...) {
        ffmpeg_release_resource();
        set_alive(false);
        BAAS_LOG_ERROR(kLog, "scrcpy.loop_unknown_error");
        return false;
    }
    return true;
}

ScreenshotFrame BAASScrcpyClient::capture_frame(
        const std::shared_ptr<FramePool>& canonical_pool,
        std::uint64_t frame_id
)
{
    const long long request_time = BAASChronoUtil::monotonic_ms();
    std::unique_lock<std::mutex> lock(frame_mutex);
    frame_cv_.wait(lock, [&]() {
        return (last_frame_arrive_time >= request_time && latest_frame_owner_ != nullptr) ||
               !alive.load(std::memory_order_acquire);
    });
    if (!alive.load(std::memory_order_acquire)) {
        throw RuntimeError("Scrcpy Client is not alive");
    }
    return ScreenshotFrame::from_published(
            latest_frame_owner_,
            frame_id,
            last_frame_arrive_time,
            canonical_pool
    );
}

bool BAASScrcpyClient::screenshot(cv::Mat& output)
{
    const ScreenshotFrame captured = capture_frame(nullptr, 0);
    output = captured.empty() ? cv::Mat() : captured.native().clone();
    return !output.empty();
}

bool BAASScrcpyClient::start()
{
    std::lock_guard<std::mutex> lifecycle_lock(lifecycle_mutex_);
    if (get_alive()) {
        BAAS_LOG_INFO(kLog, "scrcpy.already_started", "serial", client_serial_);
        return true;
    }
    if (connection == nullptr) {
        BAAS_LOG_ERROR(kLog, "scrcpy.start_null_connection");
        return false;
    }

    if (screenshotThread.joinable()) {
        screenshotThread.join();
    }

    stopping_.store(false, std::memory_order_release);
    device = connection->adb_device();
    if (!deploy_server()) {
        device.reset();
        serverStream.reset();
        BAAS_LOG_ERROR(kLog, "scrcpy.deploy_failed", "serial", client_serial_);
        return false;
    }
    if (!init_socket()) {
        device.reset();
        serverStream.reset();
        BAAS_LOG_ERROR(kLog, "scrcpy.connect_failed", "serial", client_serial_);
        return false;
    }

    set_alive(true);
    try {
        screenshotThread = std::thread(&BAASScrcpyClient::screenshot_loop, this);
    } catch (...) {
        set_alive(false);
        {
            std::lock_guard<std::mutex> video_lock(video_socket_mutex_);
            const BAASSocket_t vs = std::exchange(videoSocket, INVALID_SOCKET);
            shutdown_socket_both(vs);
            close_socket(vs);
        }
        {
            std::lock_guard<std::mutex> ctrl_lock(control_socket_mutex);
            std::lock_guard<std::mutex> fd_lock(control_fd_mutex_);
            const BAASSocket_t cs = std::exchange(controlSocket, INVALID_SOCKET);
            shutdown_socket_both(cs);
            close_socket(cs);
        }
        serverStream.reset();
        device.reset();
        throw;
    }
    return true;
}

bool BAASScrcpyClient::start_from_connected_socket()
{
    std::lock_guard<std::mutex> lifecycle_lock(lifecycle_mutex_);
    if (get_alive()) {
        return true;
    }
    if (screenshotThread.joinable()) {
        screenshotThread.join();
    }
    {
        std::lock_guard<std::mutex> video_lock(video_socket_mutex_);
        if (videoSocket == INVALID_SOCKET) {
            return false;
        }
        if (!set_nonblocking(videoSocket, true)) {
            BAAS_LOG_ERROR(kLog, "scrcpy.video_nonblocking_failed", "serial", client_serial_);
            return false;
        }
    }
    stopping_.store(false, std::memory_order_release);
    set_alive(true);
    try {
        screenshotThread = std::thread(&BAASScrcpyClient::screenshot_loop, this);
    } catch (...) {
        set_alive(false);
        throw;
    }
    return true;
}

bool BAASScrcpyClient::stop()
{
    std::lock_guard<std::mutex> lifecycle_lock(lifecycle_mutex_);
    stopping_.store(true, std::memory_order_release);
    set_alive(false);

    // Wake any blocked control recv (e.g., get_clipboard) before acquiring control_socket_mutex.
    {
        BAASSocket_t cs = INVALID_SOCKET;
        {
            std::lock_guard<std::mutex> fd_lock(control_fd_mutex_);
            cs = controlSocket;
        }
        shutdown_socket_both(cs);
    }
    {
        std::lock_guard<std::mutex> ctrl_lock(control_socket_mutex);
        BAASSocket_t cs = INVALID_SOCKET;
        {
            std::lock_guard<std::mutex> fd_lock(control_fd_mutex_);
            cs = std::exchange(controlSocket, INVALID_SOCKET);
        }
        if (cs != INVALID_SOCKET) {
            close_socket(cs);
        }
    }

    // Shut down and close videoSocket under video_socket_mutex_ BEFORE joining screenshotThread.
    {
        BAASSocket_t vs = INVALID_SOCKET;
        {
            std::lock_guard<std::mutex> video_lock(video_socket_mutex_);
            vs = std::exchange(videoSocket, INVALID_SOCKET);
        }
        if (vs != INVALID_SOCKET) {
            shutdown_socket_both(vs);
            close_socket(vs);
        }
    }

    serverStream.reset();
    device.reset();

    if (screenshotThread.joinable()) {
        screenshotThread.join();
    }

    ffmpeg_release_resource();
    BAAS_LOG_INFO(kLog, "scrcpy.stopped", "serial", client_serial_);
    return true;
}

std::shared_ptr<BAASScrcpyClient> BAASScrcpyClient::get_client(BAASConnection* connection)
{
    if (connection == nullptr) {
        throw ValueError("BAASScrcpyClient::get_client received null connection");
    }
    std::lock_guard<std::mutex> lock(clients_mutex);
    const std::string& key = connection->get_serial();
    auto it = clients.find(key);
    if (it != clients.end()) {
        if (auto existing = it->second.lock()) {
            return existing;
        }
        clients.erase(it);
    }

    auto created = std::make_shared<BAASScrcpyClient>(PassKey{}, connection);
    clients[key] = created;
    return created;
}

std::shared_ptr<BAASScrcpyClient> BAASScrcpyClient::create_for_socket(
        BAASSocket_t video_socket,
        BAASSocket_t control_socket,
        const std::string& serial
)
{
    return std::make_shared<BAASScrcpyClient>(PassKey{}, video_socket, control_socket, serial);
}

void BAASScrcpyClient::try_release_client(std::shared_ptr<BAASScrcpyClient>& client)
{
    if (client == nullptr) {
        return;
    }

    const std::string key = client->client_serial_;
    // Dropping the last strong reference destroys BAASScrcpyClient and invokes stop() cleanly.
    client.reset();

    if (!key.empty()) {
        std::lock_guard<std::mutex> lock(clients_mutex);
        auto it = clients.find(key);
        if (it != clients.end() && it->second.expired()) {
            clients.erase(it);
        }
    }
}

void BAASScrcpyClient::touch(
        int x,
        int y,
        std::uint8_t action,
        unsigned long long touch_id
)
{
    const auto resol = get_resolution();
    if (x < 0 || y < 0 || x >= resol.first || y >= resol.second) {
        BAAS_LOG_ERROR(
                kLog,
                "scrcpy.touch_out_of_bounds",
                "x",
                x,
                "y",
                y,
                "width",
                resol.first,
                "height",
                resol.second
        );
        return;
    }

    const std::uint8_t inject = ScrcpyConst::TYPE_INJECT_TOUCH_EVENT;
    const std::uint16_t cst1 = 0xFFFFU;
    const std::uint32_t cst2 = 0x1U;
    std::string msg;
    BAASStringUtil::append_big_endian(msg, inject);
    BAASStringUtil::append_big_endian(msg, action);
    BAASStringUtil::append_big_endian(msg, touch_id);
    BAASStringUtil::append_big_endian(msg, x);
    BAASStringUtil::append_big_endian(msg, y);
    BAASStringUtil::append_big_endian(msg, resol.first);
    BAASStringUtil::append_big_endian(msg, resol.second);
    BAASStringUtil::append_big_endian(msg, cst1);
    BAASStringUtil::append_big_endian(msg, cst2);
    BAASStringUtil::append_big_endian(msg, cst2);
    control_socket_send(msg);
}

void BAASScrcpyClient::keycode(
        int keycode,
        std::uint8_t action,
        int repeat
)
{
    const std::uint8_t inject = ScrcpyConst::TYPE_INJECT_KEYCODE;
    const std::uint32_t cst = 0;
    std::string msg;
    BAASStringUtil::append_big_endian(msg, inject);
    BAASStringUtil::append_big_endian(msg, action);
    BAASStringUtil::append_big_endian(msg, keycode);
    BAASStringUtil::append_big_endian(msg, repeat);
    BAASStringUtil::append_big_endian(msg, cst);
    control_socket_send(msg);
}

void BAASScrcpyClient::text(const std::string& input_text)
{
    const std::uint8_t inject = ScrcpyConst::TYPE_INJECT_TEXT;
    std::string msg;
    BAASStringUtil::append_big_endian(msg, inject);
    BAASStringUtil::append_big_endian(msg, static_cast<int>(input_text.size()));
    msg += input_text;
    control_socket_send(msg);
}

void BAASScrcpyClient::scroll(
        int x,
        int y,
        int h,
        int v
)
{
    const std::uint8_t inject = ScrcpyConst::TYPE_INJECT_SCROLL_EVENT;
    const auto resol = get_resolution();
    std::string msg;
    BAASStringUtil::append_big_endian(msg, inject);
    BAASStringUtil::append_big_endian(msg, x);
    BAASStringUtil::append_big_endian(msg, y);
    BAASStringUtil::append_big_endian(msg, resol.first);
    BAASStringUtil::append_big_endian(msg, resol.second);
    BAASStringUtil::append_big_endian(msg, h);
    BAASStringUtil::append_big_endian(msg, v);
    control_socket_send(msg);
}

void BAASScrcpyClient::back_or_turn_screen_on(std::uint8_t action)
{
    const std::uint8_t inject = ScrcpyConst::TYPE_BACK_OR_SCREEN_ON;
    std::string msg;
    BAASStringUtil::append_big_endian(msg, inject);
    BAASStringUtil::append_big_endian(msg, action);
    control_socket_send(msg);
}

void BAASScrcpyClient::expand_notification_panel()
{
    const std::uint8_t inject = ScrcpyConst::TYPE_EXPAND_NOTIFICATION_PANEL;
    std::string msg;
    BAASStringUtil::append_big_endian(msg, inject);
    control_socket_send(msg);
}

void BAASScrcpyClient::expand_settings_panel()
{
    const std::uint8_t inject = ScrcpyConst::TYPE_EXPAND_SETTINGS_PANEL;
    std::string msg;
    BAASStringUtil::append_big_endian(msg, inject);
    control_socket_send(msg);
}

void BAASScrcpyClient::collapse_panels()
{
    const std::uint8_t inject = ScrcpyConst::TYPE_COLLAPSE_PANELS;
    std::string msg;
    BAASStringUtil::append_big_endian(msg, inject);
    control_socket_send(msg);
}

std::string BAASScrcpyClient::get_clipboard()
{
    std::lock_guard<std::mutex> lock(control_socket_mutex);
    BAASSocket_t sock = INVALID_SOCKET;
    {
        std::lock_guard<std::mutex> fd_lock(control_fd_mutex_);
        sock = controlSocket;
    }
    if (sock == INVALID_SOCKET || stopping_.load(std::memory_order_acquire)) {
        return {};
    }

    (void)set_nonblocking(sock, true);
    char drain_buf[1024];
    while (!stopping_.load(std::memory_order_acquire)) {
        const int len = recv(sock, drain_buf, sizeof(drain_buf), 0);
        if (len <= 0) {
            if (len < 0 && is_eintr_error()) {
                continue;
            }
            break;
        }
    }
    if (!set_nonblocking(sock, false) || !set_socket_recv_timeout_ms(sock, kClipboardRecvTimeoutMs)) {
        return {};
    }
    if (stopping_.load(std::memory_order_acquire)) {
        return {};
    }

    const std::uint8_t inject = ScrcpyConst::TYPE_GET_CLIPBOARD;
    std::string msg;
    BAASStringUtil::append_big_endian(msg, inject);
    if (!send_all_bytes(sock, msg.data(), msg.size())) {
        return {};
    }

    const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(kClipboardRecvTimeoutMs * 2);
    unsigned char header[5] = {};
    if (!recv_exact_bounded(sock, reinterpret_cast<char*>(header), 1, stopping_, deadline) ||
        header[0] != 0) {
        return {};
    }
    if (!recv_exact_bounded(sock, reinterpret_cast<char*>(header + 1), 4, stopping_, deadline)) {
        return {};
    }
    const std::uint32_t size =
            (static_cast<std::uint32_t>(header[1]) << 24U) |
            (static_cast<std::uint32_t>(header[2]) << 16U) |
            (static_cast<std::uint32_t>(header[3]) << 8U) |
            static_cast<std::uint32_t>(header[4]);
    if (size == 0 || size > kMaxClipboardBytes) {
        if (size > kMaxClipboardBytes) {
            BAAS_LOG_WARN(kLog, "scrcpy.clipboard_too_large", "bytes", size);
        }
        return {};
    }

    std::string payload(static_cast<std::size_t>(size), '\0');
    if (!recv_exact_bounded(sock, payload.data(), payload.size(), stopping_, deadline)) {
        return {};
    }
    return payload;
}

void BAASScrcpyClient::set_clipboard(
        const std::string& input_text,
        bool paste
)
{
    const std::uint8_t inject = ScrcpyConst::TYPE_SET_CLIPBOARD;
    const std::uint8_t paste_flag = paste ? 1 : 0;
    std::string msg;
    BAASStringUtil::append_big_endian(msg, inject);
    BAASStringUtil::append_big_endian(msg, paste_flag);
    BAASStringUtil::append_big_endian(msg, static_cast<int>(input_text.size()));
    msg += input_text;
    control_socket_send(msg);
}

void BAASScrcpyClient::set_screen_power_mode(std::int8_t mode)
{
    const std::uint8_t inject = ScrcpyConst::TYPE_SET_SCREEN_POWER_MODE;
    std::string msg;
    BAASStringUtil::append_big_endian(msg, inject);
    BAASStringUtil::append_big_endian(msg, mode);
    control_socket_send(msg);
}

void BAASScrcpyClient::rotate_device()
{
    const std::uint8_t inject = ScrcpyConst::TYPE_ROTATE_DEVICE;
    std::string msg;
    BAASStringUtil::append_big_endian(msg, inject);
    control_socket_send(msg);
}

void BAASScrcpyClient::swipe(
        int start_x,
        int start_y,
        int end_x,
        int end_y,
        int step_len,
        double step_delay
)
{
    std::vector<std::pair<int, int>> points;
    insert_swipe(points, start_x, start_y, end_x, end_y, step_len);

    const int sleep_time = (std::isfinite(step_delay) && step_delay > 0.0)
            ? static_cast<int>((std::min)(
                      step_delay * 1000.0,
                      static_cast<double>((std::numeric_limits<int>::max)())
              ))
            : 0;
    touch(start_x, start_y, ScrcpyConst::ACTION_DOWN);
    for (std::size_t i = 1; i + 1 < points.size(); ++i) {
        touch(points[i].first, points[i].second, ScrcpyConst::ACTION_MOVE);
        if (sleep_time > 0) {
            BAASChronoUtil::sleepMS(sleep_time);
        }
    }
    touch(end_x, end_y, ScrcpyConst::ACTION_UP);
}

BAAS_NAMESPACE_END
