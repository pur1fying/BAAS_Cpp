#ifndef BAAS_CPP_DEVICE_BAASLDOPENGL_H_
#define BAAS_CPP_DEVICE_BAASLDOPENGL_H_

#ifdef _WIN32

#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <utility>

#include <opencv2/opencv.hpp>

#include "BAASExceptions.h"
#include "device/BAASConnection.h"
#include "device/dnopengl32.h"

BAAS_NAMESPACE_BEGIN

using CreateShotInstance = void* (*)(
        unsigned int player_index,
        unsigned int player_pid
);

class LDOpenGLError : public BAASException {
public:
    explicit LDOpenGLError(const std::string& msg)
        : BAASException(msg)
    {
    }
};

class BAASLdopengl {
public:
    struct LDPlayerInfo {
        unsigned int index = 0;
        std::string name;
        HWND topWnd = nullptr;
        HWND bndWnd = nullptr;
        bool sysBoot = false;
        DWORD playerPid = 0;
        DWORD vboxPid = 0;
        unsigned int width = 0;
        unsigned int height = 0;
        unsigned int dpi = 0;
    };

    static std::shared_ptr<BAASLdopengl> get_instance(BAASConnection* connection);

    static void release(int instance_id);

    explicit BAASLdopengl(BAASConnection* connection);

    explicit BAASLdopengl(const std::string& installPath);

    ~BAASLdopengl();

    void screenshot(cv::Mat& image);

    void detect_ldplayer_instance();

    [[nodiscard]] inline int get_instance_id() const noexcept
    {
        return instance_id;
    }

    [[nodiscard]] inline std::pair<int, int> get_screen_resolution() const noexcept
    {
        return resolution;
    }

private:
    void init_dll();

    static std::mutex connections_mutex;
    static std::map<int, std::shared_ptr<BAASLdopengl>> connections;

    LDPlayerInfo emu_info;
    BAASLogger* logger = nullptr;
    std::string ldplayer_install_path;
    int instance_id = -1;
    std::pair<int, int> resolution = {0, 0};
    HINSTANCE hDllInst = nullptr;
    CreateShotInstance createShotInstance = nullptr;
    std::string serial;
    IScreenShotClass* shot_instance = nullptr;
};

BAAS_NAMESPACE_END

#endif // _WIN32

#endif // BAAS_CPP_DEVICE_BAASLDOPENGL_H_
