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

    BAASLdopengl(const BAASLdopengl&) = delete;
    BAASLdopengl& operator=(const BAASLdopengl&) = delete;

    void screenshot(cv::Mat& image);

    void detect_ldplayer_instance();

    [[nodiscard]] int get_instance_id() const;

    [[nodiscard]] std::pair<int, int> get_screen_resolution() const;

private:
    struct HModuleDeleter {
        void operator()(HMODULE handle) const noexcept
        {
            if (handle != nullptr) {
                FreeLibrary(handle);
            }
        }
    };

    struct ShotInstanceDeleter {
        void operator()(IScreenShotClass* instance) const noexcept
        {
            if (instance != nullptr) {
                instance->release();
            }
        }
    };

    using ScopedModule = std::unique_ptr<std::remove_pointer_t<HMODULE>, HModuleDeleter>;
    using ScopedShotInstance = std::unique_ptr<IScreenShotClass, ShotInstanceDeleter>;

    void init_dll_locked();

    void detect_ldplayer_instance_locked();

    static std::mutex connections_mutex;
    static std::map<int, std::shared_ptr<BAASLdopengl>> connections;

    mutable std::mutex op_mutex_;
    LDPlayerInfo emu_info;
    std::string ldplayer_install_path;
    int instance_id = -1;
    std::pair<int, int> resolution = {0, 0};
    std::string serial;
    // Member destruction order guarantees shot_instance_ releases before FreeLibrary on dll_handle_.
    ScopedModule dll_handle_;
    CreateShotInstance createShotInstance = nullptr;
    ScopedShotInstance shot_instance_;
};

BAAS_NAMESPACE_END

#endif // _WIN32

#endif // BAAS_CPP_DEVICE_BAASLDOPENGL_H_
