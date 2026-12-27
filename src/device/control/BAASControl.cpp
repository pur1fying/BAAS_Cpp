#include "device/control/BAASControl.h"

#include <cmath>
#include <limits>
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

void validate_screen_ratio(double screen_ratio)
{
    if (!std::isfinite(screen_ratio) || screen_ratio <= 0.0) {
        throw ValueError("BAASControl screen_ratio must be finite and > 0.");
    }
}

void validate_non_negative_duration(
        double seconds,
        const char* field_name
)
{
    if (!std::isfinite(seconds) || seconds < 0.0) {
        throw ValueError(std::string("BAASControl ") + field_name + " must be finite and >= 0.");
    }
}

[[nodiscard]] int scale_coord_checked(
        int coord,
        double ratio
)
{
    const double scaled = static_cast<double>(coord) * ratio;
    const double min_i = static_cast<double>((std::numeric_limits<int>::min)());
    const double max_i = static_cast<double>((std::numeric_limits<int>::max)());
    if (!std::isfinite(scaled) || scaled < min_i || scaled > max_i) {
        throw ValueError("Scaled control coordinate overflows 32-bit int range.");
    }
    return static_cast<int>(scaled);
}

[[nodiscard]] int seconds_to_ms_checked(
        double seconds,
        const char* field_name
)
{
    validate_non_negative_duration(seconds, field_name);
    const double ms = seconds * 1000.0;
    const double max_ms = static_cast<double>((std::numeric_limits<int>::max)());
    if (!std::isfinite(ms) || ms > max_ms) {
        throw ValueError(std::string("BAASControl ") + field_name + " overflows millisecond range.");
    }
    return static_cast<int>(ms);
}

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
    validate_screen_ratio(screen_ratio);
    BAAS_LOG_DEBUG(kLog, "control.available_methods", "count", available_methods.size());
    set_control_method(method);
}

BAASControl::BAASControl(
        std::unique_ptr<BaseControl> custom_backend,
        double screen_ratio
)
    : ratio(screen_ratio)
{
    validate_screen_ratio(screen_ratio);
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
    try {
        control->init();
        exited_ = false;
    } catch (...) {
        control.reset();
        control_method.clear();
        exited_ = true;
        throw;
    }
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
    x = scale_coord_checked(x, ratio);
    y = scale_coord_checked(y, ratio);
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
    const int pre_wait_ms = seconds_to_ms_checked(pre_wait, "pre_wait");
    const int itv = seconds_to_ms_checked(click_interval, "click_interval");
    const int post_wait_ms = seconds_to_ms_checked(post_wait, "post_wait");

    gen_click_log(x, y, count, description);

    if (offset > 0) {
        set_x_y_offset(x, y, type, offset);
    }

    x = scale_coord_checked(x, ratio);
    y = scale_coord_checked(y, ratio);

    if (pre_wait_ms > 0) {
        BAASChronoUtil::sleepMS(pre_wait_ms);
    }

    for (int i = 0; i < count; ++i) {
        control->click(x, y);
        if (i < count - 1 && itv > 0) {
            BAASChronoUtil::sleepMS(itv);
        }
    }

    if (post_wait_ms > 0) {
        BAASChronoUtil::sleepMS(post_wait_ms);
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
    validate_non_negative_duration(duration, "duration");
    std::lock_guard<std::mutex> lock(action_mutex_);
    if (control == nullptr) {
        throw RuntimeError("BAASControl has no active control backend.");
    }
    set_x_y_offset(x, y, type, offset);
    x = scale_coord_checked(x, ratio);
    y = scale_coord_checked(y, ratio);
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
    validate_non_negative_duration(duration, "duration");
    std::lock_guard<std::mutex> lock(action_mutex_);
    if (control == nullptr) {
        throw RuntimeError("BAASControl has no active control backend.");
    }
    gen_swipe_log(x1, y1, x2, y2, duration);
    x1 = scale_coord_checked(x1, ratio);
    y1 = scale_coord_checked(y1, ratio);
    x2 = scale_coord_checked(x2, ratio);
    y2 = scale_coord_checked(y2, ratio);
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
    if (control != nullptr) {
        if (exit_previous && !exited_) {
            control->exit();
            exited_ = true;
        }
        control.reset();
        control_method.clear();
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
    if (method == control_method && control != nullptr && !exited_) {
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
        control_method.clear();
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
    if (size <= 0) {
        return;
    }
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
