#ifndef BAAS_CPP_DEVICE_BAASNEMU_H_
#define BAAS_CPP_DEVICE_BAASNEMU_H_

#ifdef _WIN32

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include <opencv2/opencv.hpp>

#include "BAASExceptions.h"
#include "BAASGlobals.h"
#include "BAASTypes.h"
#include "device/BAASConnection.h"

using nemuConnect = int (*)(
        const wchar_t*,
        int
);

using nemuDisconnect = void (*)(int);

using nemuCaptureDisplay = int (*)(
        int,
        unsigned int,
        int,
        int*,
        int*,
        unsigned char*
);

using nemuInputText = int (*)(
        int,
        int,
        const char*
);

using nemuInputEventTouchDown = int (*)(
        int,
        int,
        int,
        int
);

using nemuInputEventTouchUp = int (*)(
        int,
        int
);

using nemuInputEventKeyDown = int (*)(
        int,
        int,
        int
);

using nemuInputEventKeyUp = int (*)(
        int,
        int,
        int
);

BAAS_NAMESPACE_BEGIN

class NemuIpcError : public BAASException {
public:
    explicit NemuIpcError(const std::string& message)
        : BAASException(message)
    {
    }
};

class BAASNemu {
public:
    static std::shared_ptr<BAASNemu> get_instance(BAASConnection* connection);

    static void try_release(
            std::shared_ptr<BAASNemu>& nemu,
            bool try_disconnect = false
    );

    explicit BAASNemu(BAASConnection* connection);

    explicit BAASNemu(const std::string& installPath);

    ~BAASNemu();

    void reconnect();

    void connect();

    void disconnect();

    void screenshot(cv::Mat& image);

    int get_resolution(
            int connectionId,
            int displayId,
            std::pair<int, int>& out_resolution
    );

    void click(
            int x,
            int y
    );

    void click(BAASPoint point);

    void long_click(
            int x,
            int y,
            double duration
    );

    void long_click(
            BAASPoint point,
            double duration
    );

    void swipe(
            int start_x,
            int start_y,
            int end_x,
            int end_y,
            int step_len = 5,
            double step_duration = 0.005
    );

    void down(
            int x,
            int y
    ) const;

    void down(BAASPoint point) const;

    void up() const;

    void convertXY(
            int& x,
            int& y
    ) const;

    void convertXY(BAASPoint& point) const;

    void update_resolution();

    [[nodiscard]] inline std::pair<int, int> get_screen_resolution() const noexcept
    {
        return resolution;
    }

private:
    void init_dll();

    void disconnect_locked();

    static const std::vector<std::string> nemu_possible_dll_path;
    static std::mutex connections_mutex;
    static std::map<int, std::shared_ptr<BAASNemu>> connections;

    BAASLogger* logger = nullptr;
    std::string mumu_install_path;
    int instance_id = -1;
    int display_id = 0;
    int connection_id = -1;
    std::pair<int, int> resolution = {0, 0};
    std::vector<unsigned char> pixels;
    HINSTANCE hDllInst = nullptr;

    nemuConnect nemu_connect = nullptr;
    nemuDisconnect nemu_disconnect = nullptr;
    nemuCaptureDisplay nemu_capture_display = nullptr;
    nemuInputText nemu_input_text = nullptr;
    nemuInputEventTouchDown nemu_input_event_touch_down = nullptr;
    nemuInputEventTouchUp nemu_input_event_touch_up = nullptr;
    nemuInputEventKeyDown nemu_input_event_key_down = nullptr;
    nemuInputEventKeyUp nemu_input_event_key_up = nullptr;
};

BAAS_NAMESPACE_END

#endif // _WIN32

#endif // BAAS_CPP_DEVICE_BAASNEMU_H_
