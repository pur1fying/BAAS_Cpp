#include "device/control/BAASControl.h"

#include <cmath>
#include <numbers>
#include <utility>

#include "BAASExceptions.h"
#include "BAASGlobals.h"
#include "device/control/AdbControl.h"
#ifdef BAAS_DEVICE_ENABLE_SCRCPY
#include "device/control/ScrcpyControl.h"
#endif
#ifdef _WIN32
#include "device/control/NemuControl.h"
#endif // _WIN32
#include "log/BAASModuleLogger.h"
#include "utils/BAASChronoUtil.h"
#include "utils/BAASRandomUtil.h"

BAAS_NAMESPACE_BEGIN

namespace {

const auto kLog = baas_get_logger("device.control");

} // namespace

const std::set<std::string> BAASControl::available_methods = {
        "adb"
#ifdef BAAS_DEVICE_ENABLE_SCRCPY
        ,
        "scrcpy"
#endif
#ifdef _WIN32
        ,
        "nemu"
#endif // _WIN32
};

BAASControl::BAASControl(
        const std::string& method,
        double screen_ratio,
        BAASConnection* conn
)
    : ratio(screen_ratio),
      connection(conn)
{
    if (connection == nullptr) {
        throw ValueError("BAASControl received null BAASConnection pointer.");
    }
    BAAS_LOG_DEBUG(kLog, "control.available_methods", "count", available_methods.size());
    set_control_method(method);
}

BAASControl::BAASControl(
        std::unique_ptr<BaseControl> custom_backend,
        double screen_ratio
)
    : ratio(screen_ratio)
{
    set_backend(std::move(custom_backend), false);
}

BAASControl::~BAASControl()
{
    std::lock_guard<std::mutex> lock(action_mutex_);
    if (control != nullptr && !exited_) {
        try {
            control->exit();
        } catch (...) {
        }
        exited_ = true;
    }
}

void BAASControl::init_locked()
{
    if (control == nullptr) {
        throw RuntimeError("BAASControl has no active control backend.");
    }
    control->init();
    exited_ = false;
}

void BAASControl::exit_locked()
{
    if (control != nullptr && !exited_) {
        control->exit();
        exited_ = true;
    }
}

void BAASControl::init()
{
    std::lock_guard<std::mutex> lock(action_mutex_);
    init_locked();
}

void BAASControl::click(
        BAASPoint point,
        const std::string& description
)
{
    click(point.x, point.y, 1, 5, description);
}

void BAASControl::click(
        int x,
        int y,
        std::uint8_t type,
        int offset,
        const std::string& description
)
{
    std::lock_guard<std::mutex> lock(action_mutex_);
    if (control == nullptr) {
        throw RuntimeError("BAASControl has no active control backend.");
    }
    set_x_y_offset(x, y, type, offset);
    x = static_cast<int>(static_cast<double>(x) * ratio);
    y = static_cast<int>(static_cast<double>(y) * ratio);
    gen_click_log(x, y, 1, description);
    control->click(x, y);
}

void BAASControl::click(
        BAASPoint point,
        int count,
        std::uint8_t type,
        int offset,
        double click_interval,
        double pre_wait,
        double post_wait,
        const std::string& description
)
{
    click(point.x, point.y, count, type, offset, click_interval, pre_wait, post_wait, description);
}

void BAASControl::click(
        int x,
        int y,
        int count,
        std::uint8_t type,
        int offset,
        double click_interval,
        double pre_wait,
        double post_wait,
        const std::string& description
)
{
    std::lock_guard<std::mutex> lock(action_mutex_);
    if (control == nullptr) {
        throw RuntimeError("BAASControl has no active control backend.");
    }
    gen_click_log(x, y, count, description);

    if (offset > 0) {
        set_x_y_offset(x, y, type, offset);
    }

    x = static_cast<int>(static_cast<double>(x) * ratio);
    y = static_cast<int>(static_cast<double>(y) * ratio);

    if (pre_wait > 0.0) {
        BAASChronoUtil::sleepMS(static_cast<int>(pre_wait * 1000.0));
    }

    const int itv = static_cast<int>(click_interval * 1000.0);
    for (int i = 0; i < count; ++i) {
        control->click(x, y);
        if (i < count - 1 && itv > 0) {
            BAASChronoUtil::sleepMS(itv);
        }
    }

    if (post_wait > 0.0) {
        BAASChronoUtil::sleepMS(static_cast<int>(post_wait * 1000.0));
    }
}

void BAASControl::long_click(
        BAASPoint point,
        double duration,
        std::uint8_t type,
        int offset
)
{
    long_click(point.x, point.y, duration, type, offset);
}

void BAASControl::long_click(
        int x,
        int y,
        double duration,
        std::uint8_t type,
        int offset
)
{
    std::lock_guard<std::mutex> lock(action_mutex_);
    if (control == nullptr) {
        throw RuntimeError("BAASControl has no active control backend.");
    }
    set_x_y_offset(x, y, type, offset);
    x = static_cast<int>(static_cast<double>(x) * ratio);
    y = static_cast<int>(static_cast<double>(y) * ratio);
    BAAS_LOG_INFO(kLog, "control.long_click", "x", x, "y", y, "duration_sec", duration);
    control->long_click(x, y, duration);
}

void BAASControl::swipe(
        BAASPoint start,
        BAASPoint end,
        double duration
)
{
    swipe(start.x, start.y, end.x, end.y, duration);
}

void BAASControl::swipe(
        int x1,
        int y1,
        int x2,
        int y2,
        double duration
)
{
    std::lock_guard<std::mutex> lock(action_mutex_);
    if (control == nullptr) {
        throw RuntimeError("BAASControl has no active control backend.");
    }
    gen_swipe_log(x1, y1, x2, y2, duration);
    x1 = static_cast<int>(static_cast<double>(x1) * ratio);
    y1 = static_cast<int>(static_cast<double>(y1) * ratio);
    x2 = static_cast<int>(static_cast<double>(x2) * ratio);
    y2 = static_cast<int>(static_cast<double>(y2) * ratio);
    control->swipe(x1, y1, x2, y2, duration);
}

void BAASControl::set_backend(
        std::unique_ptr<BaseControl> custom_backend,
        bool exit_previous
)
{
    if (!custom_backend) {
        throw ValueError("BAASControl::set_backend received null backend.");
    }
    std::lock_guard<std::mutex> lock(action_mutex_);
    if (control != nullptr && exit_previous && !exited_) {
        control->exit();
        exited_ = true;
    }
    control_method = "custom";
    control = std::move(custom_backend);
    init_locked();
}

void BAASControl::set_control_method(
        const std::string& method,
        bool exit_previous
)
{
    if (available_methods.find(method) == available_methods.end()) {
        BAAS_LOG_CRIT(kLog, "control.unsupported_method", "method", method);
        throw RequestHumanTakeOver("Unsupported control method: " + method);
    }

    std::lock_guard<std::mutex> lock(action_mutex_);
    if (method == control_method && control != nullptr) {
        BAAS_LOG_DEBUG(kLog, "control.method_unchanged", "method", method);
        return;
    }

    if (control != nullptr) {
        if (exit_previous && !exited_) {
            BAAS_LOG_INFO(kLog, "control.method_exit", "method", control_method);
            control->exit();
            exited_ = true;
        }
        control.reset();
    }

    control_method = method;
    if (control_method == "adb") {
        control = std::make_unique<AdbControl>(connection);
    }
#ifdef BAAS_DEVICE_ENABLE_SCRCPY
    else if (control_method == "scrcpy") {
        control = std::make_unique<ScrcpyControl>(connection);
    }
#endif
#ifdef _WIN32
    else if (control_method == "nemu") {
        control = std::make_unique<NemuControl>(connection);
    }
#endif // _WIN32
    init_locked();
}

void BAASControl::set_x_y_offset(
        int& x,
        int& y,
        std::uint8_t type,
        int size
)
{
    switch (type) {
        case OFFSET_TYPE_NOCHANGE:
            break;
        case OFFSET_TYPE_RECTANGLE: {
            x += BAASRandomUtil::genRandInt(-size, size);
            y += BAASRandomUtil::genRandInt(-size, size);
            break;
        }
        case OFFSET_TYPE_CIRCLE: {
            const double angle = BAASRandomUtil::genRandDouble(0.0, 2.0 * std::numbers::pi);
            x += static_cast<int>(static_cast<double>(size) * std::cos(angle));
            y += static_cast<int>(static_cast<double>(size) * std::sin(angle));
            break;
        }
        default:
            BAAS_LOG_ERROR(kLog, "control.invalid_offset_type", "type", static_cast<int>(type));
            break;
    }
}

void BAASControl::exit()
{
    std::lock_guard<std::mutex> lock(action_mutex_);
    exit_locked();
}

void BAASControl::gen_click_log(
        int x,
        int y,
        int count,
        const std::string& description
)
{
    if (description.empty()) {
        BAAS_LOG_INFO(kLog, "control.click", "x", x, "y", y, "count", count);
    } else {
        BAAS_LOG_INFO(kLog, "control.click", "x", x, "y", y, "count", count, "desc", description);
    }
}

void BAASControl::gen_swipe_log(
        int x1,
        int y1,
        int x2,
        int y2,
        double duration
)
{
    BAAS_LOG_INFO(
            kLog,
            "control.swipe",
            "x1",
            x1,
            "y1",
            y1,
            "x2",
            x2,
            "y2",
            y2,
            "duration_sec",
            duration
    );
}

BAAS_NAMESPACE_END
