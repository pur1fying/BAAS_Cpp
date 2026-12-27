#ifndef BAAS_CPP_DEVICE_BAASNEMU_H_
#define BAAS_CPP_DEVICE_BAASNEMU_H_

#ifdef _WIN32

#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include <opencv2/core/mat.hpp>

#include "BAASExceptions.h"
#include "BAASTypes.h"
#include "device/BAASConnection.h"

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

    explicit BAASNemu(BAASConnection* connection);

    explicit BAASNemu(const std::string& install_path);

    ~BAASNemu();

    BAASNemu(const BAASNemu&) = delete;
    BAASNemu& operator=(const BAASNemu&) = delete;

    void reconnect();

    void connect();

    void disconnect();

    void screenshot_into(cv::Mat& dst_bgr);

    void screenshot(cv::Mat& image);

    int get_resolution(
            int connection_id,
            int display_id,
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
    );

    void down(BAASPoint point);

    void up();

    void update_resolution();

    static constexpr int kMaxTouchContacts = 10;

    [[nodiscard]] static bool validate_touch_target(
            int connection_id,
            int display_id,
            int x,
            int y,
            std::pair<int, int> resolution,
            int finger_id = 0
    ) noexcept;

    [[nodiscard]] std::pair<int, int> get_screen_resolution() const;

private:
    struct NativeLibrary;
    struct AlignedByteBuffer;

    using InstanceKey = std::pair<std::wstring, int>;

    static InstanceKey make_instance_key(
            const std::string& install_path,
            int instance_id
    );

    void init_dll();

    void connect_locked();

    void disconnect_locked();

    void reconnect_locked();

    void ensure_pixel_capacity_locked(
            int width,
            int height
    );

    void down_locked(
            int x,
            int y
    ) const;

    void up_locked() const;

    int get_resolution_locked(
            int target_connection_id,
            int target_display_id,
            std::pair<int, int>& out_resolution
    ) const;

    static const std::vector<std::wstring> nemu_possible_dll_path;
    static std::mutex connections_mutex;
    static std::map<InstanceKey, std::weak_ptr<BAASNemu>> connections;

    mutable std::mutex ipc_mtx_;
    std::string mumu_install_path;
    std::wstring w_mumu_install_path_;
    int instance_id = -1;
    int display_id = 0;
    int connection_id = -1;
    std::pair<int, int> resolution = {0, 0};
    std::unique_ptr<AlignedByteBuffer> pixels_;
    std::unique_ptr<NativeLibrary> lib_;
};

BAAS_NAMESPACE_END

#endif // _WIN32

#endif // BAAS_CPP_DEVICE_BAASNEMU_H_
