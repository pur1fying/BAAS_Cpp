#ifndef BAAS_CPP_DEVICE_CONTROL_BAASCONTROL_H_
#define BAAS_CPP_DEVICE_CONTROL_BAASCONTROL_H_

#include <cstdint>
#include <memory>
#include <mutex>
#include <set>
#include <string>

#include "BAASTypes.h"
#include "device/control/BaseControl.h"

#define OFFSET_TYPE_NOCHANGE 0
#define OFFSET_TYPE_RECTANGLE 1
#define OFFSET_TYPE_CIRCLE 2

BAAS_NAMESPACE_BEGIN

class BAASControl {
public:
    BAASControl(
            const std::string& method,
            double screen_ratio,
            BAASConnection* connection
    );

    BAASControl(
            std::unique_ptr<BaseControl> custom_backend,
            double screen_ratio = 1.0
    );

    ~BAASControl();

    BAASControl(const BAASControl&) = delete;
    BAASControl& operator=(const BAASControl&) = delete;

    void init();

    void click(
            BAASPoint point,
            const std::string& description = ""
    );

    void click(
            int x,
            int y,
            std::uint8_t type = 1,
            int offset = 5,
            const std::string& description = ""
    );

    void click(
            BAASPoint point,
            int count,
            std::uint8_t type = 1,
            int offset = 5,
            double interval = 0.0,
            double pre_wait = 0.0,
            double post_wait = 0.0,
            const std::string& description = ""
    );

    void click(
            int x,
            int y,
            int count,
            std::uint8_t type = 1,
            int offset = 5,
            double click_interval = 0.0,
            double pre_wait = 0.0,
            double post_wait = 0.0,
            const std::string& description = ""
    );

    void long_click(
            BAASPoint point,
            double duration,
            std::uint8_t type = 1,
            int offset = 5
    );

    void long_click(
            int x,
            int y,
            double duration,
            std::uint8_t type = 1,
            int offset = 5
    );

    void swipe(
            BAASPoint start,
            BAASPoint end,
            double duration
    );

    void swipe(
            int x1,
            int y1,
            int x2,
            int y2,
            double duration
    );

    void exit();

    void set_control_method(
            const std::string& method,
            bool exit_previous = true
    );

    void set_backend(
            std::unique_ptr<BaseControl> custom_backend,
            bool exit_previous = true
    );

    void set_x_y_offset(
            int& x,
            int& y,
            std::uint8_t type,
            int size
    );

    void gen_click_log(
            int x,
            int y,
            int count = 1,
            const std::string& description = ""
    );

    void gen_swipe_log(
            int x1,
            int y1,
            int x2,
            int y2,
            double duration
    );

private:
    void init_locked();

    void exit_locked();

    mutable std::mutex action_mutex_;
    double ratio = 1.0;
    BAASConnection* connection = nullptr;
    std::string control_method;
    std::unique_ptr<BaseControl> control;
    bool exited_ = true;

    static const std::set<std::string> available_methods;
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_DEVICE_CONTROL_BAASCONTROL_H_
