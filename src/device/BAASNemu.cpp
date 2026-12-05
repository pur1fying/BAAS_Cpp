#include "device/BAASNemu.h"

#ifdef _WIN32

#include "device/utils.h"
#include "utils/BAASChronoUtil.h"
#include "utils/BAASStringUtil.h"

BAAS_NAMESPACE_BEGIN

std::mutex BAASNemu::connections_mutex;
std::map<int, std::shared_ptr<BAASNemu>> BAASNemu::connections;

const std::vector<std::string> BAASNemu::nemu_possible_dll_path = {
    "./shell/sdk/external_renderer_ipc.dll",
    "./nx_device/12.0/shell/sdk/external_renderer_ipc.dll",
};

std::shared_ptr<BAASNemu> BAASNemu::get_instance(BAASConnection* connection)
{
    std::lock_guard<std::mutex> lock(connections_mutex);
    const std::string mm_path = connection->emulator_folder_path();
    const int id = MuMu_serial2instance_id(connection->get_serial());
    for (const auto& [conn_id, conn_ptr] : connections) {
        if (conn_ptr != nullptr && conn_ptr->mumu_install_path == mm_path && conn_ptr->instance_id == id) {
            return conn_ptr;
        }
    }
    auto temp = std::make_shared<BAASNemu>(connection);
    connections[temp->connection_id] = temp;
    return temp;
}

BAASNemu::BAASNemu(BAASConnection* connection)
    : logger(connection->get_logger()),
      mumu_install_path(connection->emulator_folder_path()),
      instance_id(MuMu_serial2instance_id(connection->get_serial())),
      display_id(0)
{
    init_dll();
    connect();
}

BAASNemu::BAASNemu(const std::string& installPath)
    : logger(BAASGlobalLogger),
      mumu_install_path(installPath),
      instance_id(0),
      display_id(0)
{
    init_dll();
    connect();
}

BAASNemu::~BAASNemu()
{
    if (connection_id > 0 && nemu_disconnect != nullptr) {
        nemu_disconnect(connection_id);
        connection_id = -1;
    }
    if (hDllInst != nullptr) {
        FreeLibrary(hDllInst);
        hDllInst = nullptr;
    }
}

void BAASNemu::connect()
{
    std::wstring w_mumu_install_path;
    BAASStringUtil::str2wstr(mumu_install_path, w_mumu_install_path);
    connection_id = nemu_connect(w_mumu_install_path.c_str(), instance_id);
    if (connection_id == 0) {
        if (logger != nullptr) {
            logger->BAASError("Nemu connect failed");
        }
        connection_id = -1;
        throw NemuIpcError("Nemu connect failed");
    }
    if (get_resolution(connection_id, display_id, resolution) > 0) {
        if (logger != nullptr) {
            logger->BAASError("Nemu get display resolution failed.");
        }
        nemu_disconnect(connection_id);
        connection_id = -1;
        throw NemuIpcError("Nemu get display resolution failed");
    }
    pixels.resize(static_cast<std::size_t>(resolution.first) * static_cast<std::size_t>(resolution.second) * 4ULL);
    if (logger != nullptr) {
        const std::vector<std::string> msg = {
                "Nemu connected :   {",
                "                   MuMuPath:\t" + mumu_install_path,
                "                   DisplayID:\t" + std::to_string(display_id),
                "                   ConnID:   \t" + std::to_string(connection_id),
                "                   Resolution:\t" + std::to_string(resolution.first) + "x" +
                        std::to_string(resolution.second),
                "                   }"
        };
        logger->BAASInfo(msg);
    }
}

void BAASNemu::disconnect_locked()
{
    if (connection_id <= 0) {
        return;
    }
    const int old_id = connection_id;
    connection_id = -1;
    connections.erase(old_id);
    if (nemu_disconnect != nullptr) {
        nemu_disconnect(old_id);
    }
}

void BAASNemu::disconnect()
{
    std::lock_guard<std::mutex> lock(connections_mutex);
    disconnect_locked();
}

void BAASNemu::screenshot(cv::Mat& image)
{
    if (nemu_capture_display(
                connection_id,
                0,
                static_cast<int>(pixels.size()),
                &resolution.first,
                &resolution.second,
                pixels.data()
        ) != 0) {
        if (BAASGlobalLogger != nullptr) {
            BAASGlobalLogger->BAASError("Nemu capture display failed");
        }
        throw NemuIpcError("Nemu capture display failed");
    }

    cv::Mat temp(resolution.second, resolution.first, CV_8UC4, pixels.data());
    cv::cvtColor(temp, image, cv::COLOR_BGRA2RGB);
    cv::flip(image, image, 0);
}

int BAASNemu::get_resolution(
        int connectionId,
        int displayId,
        std::pair<int, int>& out_resolution
)
{
    return nemu_capture_display(
            connectionId,
            displayId,
            0,
            &out_resolution.first,
            &out_resolution.second,
            nullptr
    );
}

void BAASNemu::click(
        int x,
        int y
)
{
    update_resolution();
    down(x, y);
    up();
}

void BAASNemu::click(BAASPoint point)
{
    click(point.x, point.y);
}

void BAASNemu::long_click(
        int x,
        int y,
        double duration
)
{
    update_resolution();
    down(x, y);
    BAASChronoUtil::sleepMS(static_cast<int>(duration * 1000.0));
    up();
}

void BAASNemu::long_click(
        BAASPoint point,
        double duration
)
{
    long_click(point.x, point.y, duration);
}

void BAASNemu::swipe(
        int start_x,
        int start_y,
        int end_x,
        int end_y,
        int step_len,
        double step_duration
)
{
    update_resolution();
    std::vector<std::pair<int, int>> points;
    insert_swipe(points, start_x, start_y, end_x, end_y, step_len);

    const int sleep_time = static_cast<int>(step_duration * 1000.0);
    down(start_x, start_y);
    for (std::size_t i = 1; i < points.size(); ++i) {
        BAASChronoUtil::sleepMS(sleep_time);
        down(points[i].first, points[i].second);
    }
    up();
}

void BAASNemu::down(
        int x,
        int y
) const
{
    if (nemu_input_event_touch_down(connection_id, display_id, x, y) > 0) {
        throw NemuIpcError("nemu_input_event_touch_down failed");
    }
}

void BAASNemu::down(BAASPoint point) const
{
    down(point.x, point.y);
}

void BAASNemu::convertXY(
        int& x,
        int& y
) const
{
    if (resolution.first < resolution.second) {
        return;
    }
    const int temp = x;
    x = resolution.second - y;
    y = temp;
}

void BAASNemu::convertXY(BAASPoint& point) const
{
    const int temp = point.x;
    point.x = resolution.second - point.y;
    point.y = temp;
}

void BAASNemu::init_dll()
{
    std::vector<std::string> candidate_paths;
    for (const auto& extra_path : BAASNemu::nemu_possible_dll_path) {
        const std::string full_path = (std::filesystem::path(mumu_install_path) / extra_path).string();
        candidate_paths.push_back(full_path);
        if (!std::filesystem::exists(full_path)) {
            continue;
        }
        hDllInst = LoadLibraryA(full_path.c_str());
        if (hDllInst != nullptr) {
            break;
        }
        if (logger != nullptr) {
            logger->BAASError("ipc_dll = " + full_path + " exists but cannot be loaded.");
        }
    }

    if (hDllInst == nullptr) {
        if (logger != nullptr) {
            logger->BAASError("NemuIpc requires MuMu12 version >= 3.8.13, please check your version.");
            logger->BAASError(candidate_paths);
        }
        throw NemuIpcError(
                "Nemu dll not found, please check your MuMu Player 12 version and install path in BAAS settings"
        );
    }

    nemu_connect = reinterpret_cast<nemuConnect>(GetProcAddress(hDllInst, "nemu_connect"));
    nemu_disconnect = reinterpret_cast<nemuDisconnect>(GetProcAddress(hDllInst, "nemu_disconnect"));
    nemu_capture_display = reinterpret_cast<nemuCaptureDisplay>(GetProcAddress(hDllInst, "nemu_capture_display"));
    nemu_input_text = reinterpret_cast<nemuInputText>(GetProcAddress(hDllInst, "nemu_input_text"));
    nemu_input_event_touch_down =
            reinterpret_cast<nemuInputEventTouchDown>(GetProcAddress(hDllInst, "nemu_input_event_touch_down"));
    nemu_input_event_touch_up =
            reinterpret_cast<nemuInputEventTouchUp>(GetProcAddress(hDllInst, "nemu_input_event_touch_up"));
    nemu_input_event_key_down =
            reinterpret_cast<nemuInputEventKeyDown>(GetProcAddress(hDllInst, "nemu_input_event_key_down"));
    nemu_input_event_key_up =
            reinterpret_cast<nemuInputEventKeyUp>(GetProcAddress(hDllInst, "nemu_input_event_key_up"));
}

void BAASNemu::up() const
{
    if (nemu_input_event_touch_up(connection_id, display_id) > 0) {
        throw NemuIpcError("nemu_input_event_touch_up failed");
    }
}

void BAASNemu::reconnect()
{
    disconnect();
    connect();
}

void BAASNemu::update_resolution()
{
    std::pair<int, int> new_resolution;
    if (get_resolution(connection_id, display_id, new_resolution) > 0) {
        if (logger != nullptr) {
            logger->BAASError("Nemu get display resolution failed.");
        }
        throw NemuIpcError("Nemu get display resolution failed");
    }
    if (new_resolution != resolution) {
        if (logger != nullptr) {
            logger->BAASInfo(
                    "Resolution changed : " + std::to_string(resolution.first) + "x" +
                    std::to_string(resolution.second) + " -> " + std::to_string(new_resolution.first) + "x" +
                    std::to_string(new_resolution.second)
            );
        }
        resolution = new_resolution;
    }
}

void BAASNemu::try_release(
        std::shared_ptr<BAASNemu>& nemu,
        bool try_disconnect
)
{
    if (nemu == nullptr) {
        return;
    }
    std::lock_guard<std::mutex> lock(connections_mutex);
    const int connectionId = nemu->connection_id;
    nemu.reset();

    auto it = connections.find(connectionId);
    if (it == connections.end()) {
        return;
    }
    if (try_disconnect && it->second.use_count() == 1) {
        std::shared_ptr<BAASNemu> owned = std::move(it->second);
        connections.erase(it);
        if (owned != nullptr) {
            owned->disconnect_locked();
        }
        if (BAASGlobalLogger != nullptr) {
            BAASGlobalLogger->BAASInfo("Nemu connection [ " + std::to_string(connectionId) + " ] disconnected.");
        }
    }
}

BAAS_NAMESPACE_END

#endif // _WIN32
