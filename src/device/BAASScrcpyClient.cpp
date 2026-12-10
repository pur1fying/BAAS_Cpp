#include "device/BAASScrcpyClient.h"

#include <cassert>
#include <cerrno>
#include <chrono>
#include <filesystem>
#include <format>

#include "BAASGlobals.h"
#include "device/utils.h"
#include "utils/BAASStringUtil.h"

BAAS_NAMESPACE_BEGIN

std::mutex BAASScrcpyClient::clients_mutex;
std::map<std::string, std::shared_ptr<BAASScrcpyClient>> BAASScrcpyClient::clients;

BAASScrcpyClient::BAASScrcpyClient(BAASConnection* conn)
    : logger(conn->get_logger()),
      connection(conn),
      client_serial_(conn->get_serial())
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
        last_frame_arrive_time = BAASChronoUtil::getCurrentTimeMS();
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

void BAASScrcpyClient::control_socket_send(const std::string& msg)
{
    std::lock_guard<std::mutex> lock(control_socket_mutex);
    if (controlSocket != INVALID_SOCKET) {
        send(controlSocket, msg.c_str(), static_cast<int>(msg.size()), 0);
    }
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
    try {
        connection->adb_push(scrcpyJarPath.string(), scrcpyJar_REMOTE_DIR.string());
    } catch (const AdbError& e) {
        if (logger != nullptr) {
            logger->BAASError(std::string("Fail to push scrcpy-server : ") + e.what());
        }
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
        if (logger != nullptr) {
            logger->BAASInfo("Create Server Stream.");
        }
        serverStream = device->shellStream(cmd, 3000.0);
        const std::string ret = serverStream->readFully(10);
        if (logger != nullptr) {
            logger->BAASInfo("Server response : " + ret);
        }
        if (ret.find("Aborted") != std::string::npos) {
            throw ScrcpyError("Aborted");
        }
        if (ret.find("[server] E") != std::string::npos) {
            std::string ret_err;
            serverStream->readUntilClose(ret_err);
            if (logger != nullptr) {
                logger->BAASError(ret);
            }
            if (ret.find("match the client") != std::string::npos) {
                throw ScrcpyError("Server version does not match the client.");
            }
            throw ScrcpyError("Unknown Server Error");
        }
    } catch (const AdbError& e) {
        if (logger != nullptr) {
            logger->BAASError(std::string("Fail to start scrcpy server : ") + e.what());
        }
        return false;
    }
    return true;
}

bool BAASScrcpyClient::init_socket()
{
    std::unique_ptr<BAASAdbConnection> video_stream;
    if (logger != nullptr) {
        logger->BAASInfo("Create Video Stream.");
    }
    for (int i = 1; i <= 30; ++i) {
        try {
            video_stream = device->createConnection(Network::LOCAL_ABSTRACT, "scrcpy");
            break;
        } catch (const AdbError& e) {
            video_stream.reset();
            if (logger != nullptr) {
                logger->BAASInfo(e.what());
            }
            BAASChronoUtil::sleepMS(100);
        }
    }
    if (!video_stream) {
        if (logger != nullptr) {
            logger->BAASError("Can't connect to Scrcpy server after 30 attempts");
        }
        throw ScrcpyError("Server Connect Error");
    }

    std::string buffer = video_stream->readFully(1);
    if (buffer.size() != 1 || buffer[0] != 0) {
        if (logger != nullptr) {
            logger->BAASError("Invalid scrcpy server response");
        }
        return false;
    }

    if (logger != nullptr) {
        logger->BAASInfo("Create Control Stream.");
    }
    std::unique_ptr<BAASAdbConnection> control_stream =
            device->createConnection(Network::LOCAL_ABSTRACT, "scrcpy");
    device.reset();

    buffer = video_stream->readFully(64);
    if (logger != nullptr) {
        logger->BAASInfo("Device name : " + buffer);
    }
    buffer = video_stream->readFully(4);
    set_resolution(
            static_cast<std::uint16_t>(BAASStringUtil::unsignedBinary2int(buffer.substr(0, 2), 2)),
            static_cast<std::uint16_t>(BAASStringUtil::unsignedBinary2int(buffer.substr(2, 2), 2))
    );
    const auto resol = get_resolution();
    if (logger != nullptr) {
        logger->BAASInfo("Resolution : " + std::to_string(resol.first) + "x" + std::to_string(resol.second));
    }

    const bool nonblocking_ok = set_nonblocking(video_stream->getConnection(), true);
    if (logger != nullptr) {
        logger->BAASInfo("Set video socket non-blocking : " + std::to_string(nonblocking_ok));
    }

    videoSocket = video_stream->releaseSocket();
    controlSocket = control_stream->releaseSocket();
    return true;
}

bool BAASScrcpyClient::screenshot_loop()
{
    try {
        ffmpeg_init();
        while (get_alive()) {
            char* rawH264 = ret_buffer_.data();
            int dataSize = recv(videoSocket, rawH264, static_cast<int>(ret_buffer_.size()), 0);
            if (dataSize <= 0) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
                continue;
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
                        if (logger != nullptr) {
                            logger->BAASInfo(
                                    "Device Resolution changed : " + std::to_string(resol.first) + "x" +
                                    std::to_string(resol.second) + " --> " + std::to_string(width) + "x" +
                                    std::to_string(height)
                            );
                        }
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
                        last_frame_arrive_time = BAASChronoUtil::getCurrentTimeMS();
                    }
                    frame_cv_.notify_all();
                }
            }
        }
        ffmpeg_release_resource();
    } catch (const std::exception& e) {
        ffmpeg_release_resource();
        set_alive(false);
        if (logger != nullptr) {
            logger->BAASError(e.what());
        }
        return false;
    } catch (...) {
        ffmpeg_release_resource();
        set_alive(false);
        if (logger != nullptr) {
            logger->BAASError("Unknown Error in BAASScrcpyClient::screenshot_loop");
        }
        return false;
    }
    return true;
}

ScreenshotFrame BAASScrcpyClient::capture_frame(
        const std::shared_ptr<FramePool>& canonical_pool,
        std::uint64_t frame_id
)
{
    const long long request_time = BAASChronoUtil::getCurrentTimeMS();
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
        if (logger != nullptr) {
            logger->BAASInfo("Client already started.");
        }
        return true;
    }

    if (screenshotThread.joinable()) {
        screenshotThread.join();
    }

    device = connection->adb_device();
    if (!deploy_server()) {
        device.reset();
        serverStream.reset();
        if (logger != nullptr) {
            logger->BAASError("Fail to deploy scrcpy server.");
        }
        return false;
    }
    if (!init_socket()) {
        device.reset();
        serverStream.reset();
        if (logger != nullptr) {
            logger->BAASError("Cannot connect to scrcpy server.");
        }
        return false;
    }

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
    if (logger != nullptr) {
        logger->BAASInfo("Scrcpy Client Stopped.");
    }
    return true;
}

std::shared_ptr<BAASScrcpyClient> BAASScrcpyClient::get_client(BAASConnection* connection)
{
    std::lock_guard<std::mutex> lock(clients_mutex);
    const std::string& key = connection->get_serial();
    auto it = clients.find(key);
    if (it != clients.end() && it->second != nullptr) {
        return it->second;
    }

    std::shared_ptr<BAASScrcpyClient> sha_ptr(new BAASScrcpyClient(connection));
    clients[key] = sha_ptr;
    return sha_ptr;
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
        } else if (it->second != nullptr && it->second->logger != nullptr) {
            it->second->logger->BAASInfo(
                    "Scrcpy instance [ " + key + " ] use count : " + std::to_string(it->second.use_count())
            );
        }
    }

    if (to_stop != nullptr) {
        if (to_stop->logger != nullptr) {
            to_stop->logger->BAASInfo("Stop Scrcpy instance [ " + to_stop->client_serial_ + " ]");
        }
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
        if (logger != nullptr) {
            logger->BAASError(
                    "Scrcpy Touch out of screen : ( " + std::to_string(x) + ", " + std::to_string(y) + " )"
            );
        }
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
    set_nonblocking(controlSocket, true);
    char drain_buf[1024];
    while (true) {
        const int len = recv(controlSocket, drain_buf, sizeof(drain_buf), 0);
        if (len <= 0) {
#ifdef _WIN32
            const int error = WSAGetLastError();
            if (len == 0 || error == WSAEWOULDBLOCK || error == WSAENOTCONN) {
                break;
            }
#elif UNIX_LIKE_PLATFORM
            if (len == 0 || errno == EAGAIN || errno == EWOULDBLOCK || errno == ENOTCONN) {
                break;
            }
#endif
        }
    }
    set_nonblocking(controlSocket, false);

    const std::uint8_t inject = ScrcpyConst::TYPE_GET_CLIPBOARD;
    std::string msg;
    BAASStringUtil::append_big_endian(msg, inject);
    control_socket_send(msg);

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
