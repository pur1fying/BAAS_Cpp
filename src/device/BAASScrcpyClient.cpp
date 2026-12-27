#include "device/BAASScrcpyClient.h"

#include <cerrno>
#include <chrono>
#include <filesystem>
#include <format>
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

bool send_all_bytes(
        BAASSocket_t sock,
        const char* data,
        std::size_t length
) noexcept
{
    if (sock == INVALID_SOCKET) {
        return false;
    }
    std::size_t total_sent = 0;
    while (total_sent < length) {
        const int chunk = static_cast<int>(length - total_sent);
        const int sent = send(sock, data + total_sent, chunk, 0);
        if (sent <= 0) {
            return false;
        }
        total_sent += static_cast<std::size_t>(sent);
    }
    return true;
}

} // namespace

std::mutex BAASScrcpyClient::clients_mutex;
std::map<std::string, std::shared_ptr<BAASScrcpyClient>> BAASScrcpyClient::clients;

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
    if (controlSocket != INVALID_SOCKET && !msg.empty()) {
        (void)send_all_bytes(controlSocket, msg.data(), msg.size());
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

    const bool nonblocking_ok = set_nonblocking(video_stream->getConnection(), true);
    BAAS_LOG_DEBUG(kLog, "scrcpy.video_nonblocking", "ok", nonblocking_ok);

    videoSocket = video_stream->releaseSocket();
    controlSocket = control_stream->releaseSocket();
    return true;
}

bool BAASScrcpyClient::screenshot_loop()
{
    try {
        ffmpeg_init();
        while (get_alive()) {
            if (videoSocket == INVALID_SOCKET) {
                BAAS_LOG_ERROR(kLog, "scrcpy.invalid_video_socket", "serial", client_serial_);
                set_alive(false);
                break;
            }
            char* rawH264 = ret_buffer_.data();
            int dataSize = recv(videoSocket, rawH264, static_cast<int>(ret_buffer_.size()), 0);
            if (dataSize == 0) {
                // Server closed the video stream (EOF): stop loop and wake all frame waiters.
                BAAS_LOG_WARN(kLog, "scrcpy.video_eof", "serial", client_serial_);
                set_alive(false);
                break;
            }
            if (dataSize < 0) {
                int err = 0;
                if (is_transient_recv_error(err)) {
                    wait_video_readable(videoSocket, 5);
                    continue;
                }
                BAAS_LOG_ERROR(
                        kLog,
                        "scrcpy.video_recv_error",
                        "serial",
                        client_serial_,
                        "error_code",
                        err
                );
                set_alive(false);
                break;
            }
            while (dataSize > 0) {
                if (packet == nullptr || frame == nullptr) {
                    ffmpeg_release_resource();
                    throw ScrcpyError("Cannot allocate packet or frame");
                }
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
                if (parsed <= 0) {
                    break;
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
    screenshotThread = std::thread(&BAASScrcpyClient::screenshot_loop, this);
    return true;
}

bool BAASScrcpyClient::start_from_connected_socket()
{
    if (get_alive()) {
        return true;
    }
    if (videoSocket == INVALID_SOCKET) {
        return false;
    }
    if (screenshotThread.joinable()) {
        screenshotThread.join();
    }
    (void)set_nonblocking(videoSocket, true);
    set_alive(true);
    screenshotThread = std::thread(&BAASScrcpyClient::screenshot_loop, this);
    return true;
}

bool BAASScrcpyClient::stop()
{
    set_alive(false);

    if (screenshotThread.joinable()) {
        screenshotThread.join();
    }

    device.reset();
    serverStream.reset();

    if (videoSocket != INVALID_SOCKET) {
        close_socket(videoSocket);
        videoSocket = INVALID_SOCKET;
    }

    {
        std::lock_guard<std::mutex> lock(control_socket_mutex);
        if (controlSocket != INVALID_SOCKET) {
            close_socket(controlSocket);
            controlSocket = INVALID_SOCKET;
        }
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
    if (it != clients.end() && it->second != nullptr) {
        return it->second;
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

    std::shared_ptr<BAASScrcpyClient> to_stop;
    {
        std::lock_guard<std::mutex> lock(clients_mutex);
        const std::string key = client->client_serial_;
        client.reset();

        auto it = clients.find(key);
        if (it == clients.end()) {
            return;
        }
        if (it->second.use_count() <= 1) {
            to_stop = std::move(it->second);
            clients.erase(it);
        } else if (it->second != nullptr) {
            BAAS_LOG_DEBUG(kLog, "scrcpy.client_retained", "serial", key, "use_count", it->second.use_count());
        }
    }

    if (to_stop != nullptr) {
        BAAS_LOG_INFO(kLog, "scrcpy.stopping_instance", "serial", to_stop->client_serial_);
        to_stop->stop();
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
    if (controlSocket == INVALID_SOCKET) {
        return {};
    }

    (void)set_nonblocking(controlSocket, true);
    char drain_buf[1024];
    while (true) {
        const int len = recv(controlSocket, drain_buf, sizeof(drain_buf), 0);
        if (len <= 0) {
#ifdef _WIN32
            if (len < 0 && WSAGetLastError() == WSAEINTR) {
                continue;
            }
#elif UNIX_LIKE_PLATFORM
            if (len < 0 && errno == EINTR) {
                continue;
            }
#endif
            break;
        }
    }
    (void)set_nonblocking(controlSocket, false);

    const std::uint8_t inject = ScrcpyConst::TYPE_GET_CLIPBOARD;
    std::string msg;
    BAASStringUtil::append_big_endian(msg, inject);
    control_socket_send_locked(msg);

    unsigned char header[5] = {};
    if (recv(controlSocket, reinterpret_cast<char*>(header), 1, 0) != 1 || header[0] != 0) {
        return {};
    }
    if (recv(controlSocket, reinterpret_cast<char*>(header + 1), 4, 0) != 4) {
        return {};
    }
    const int size = (static_cast<int>(header[1]) << 24) |
                     (static_cast<int>(header[2]) << 16) |
                     (static_cast<int>(header[3]) << 8) |
                     static_cast<int>(header[4]);
    if (size <= 0) {
        return {};
    }
    std::string payload(static_cast<std::size_t>(size), '\0');
    const int received = recv(controlSocket, payload.data(), size, 0);
    if (received < 0) {
        return {};
    }
    payload.resize(static_cast<std::size_t>(received));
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

    const int sleep_time = static_cast<int>(step_delay * 1000.0);
    touch(start_x, start_y, ScrcpyConst::ACTION_DOWN);
    for (std::size_t i = 1; i + 1 < points.size(); ++i) {
        touch(points[i].first, points[i].second, ScrcpyConst::ACTION_MOVE);
        BAASChronoUtil::sleepMS(sleep_time);
    }
    touch(end_x, end_y, ScrcpyConst::ACTION_UP);
}

BAAS_NAMESPACE_END
