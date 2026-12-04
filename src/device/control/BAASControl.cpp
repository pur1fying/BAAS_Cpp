#include "device/control/BAASControl.h"

#include <cassert>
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
#include "utils/BAASChronoUtil.h"
#include "utils/BAASRandomUtil.h"

BAAS_NAMESPACE_BEGIN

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
    : logger(conn != nullptr ? conn->get_logger() : BAASGlobalLogger),
      ratio(screen_ratio),
      connection(conn)
{
    assert(connection != nullptr);
    if (logger != nullptr) {
        logger->BAASInfo("Available control methods : ");
        int cnt = 0;
        for (const auto& m : available_methods) {
            logger->BAASInfo(std::to_string(++cnt) + " : " + m);
        }
    }
    set_control_method(method);
}

BAASControl::BAASControl(
        std::unique_ptr<BaseControl> custom_backend,
        double screen_ratio,
        BAASLogger* explicit_logger
)
    : logger(explicit_logger != nullptr ? explicit_logger : BAASGlobalLogger),
      ratio(screen_ratio)
{
    set_backend(std::move(custom_backend), false);
}

BAASControl::~BAASControl()
{
    if (control != nullptr && !exited_) {
        try {
            control->exit();
        } catch (...) {
        }
        exited_ = true;
    }
}

void BAASControl::init()
{
    control->init();
    exited_ = false;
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
    set_x_y_offset(x, y, type, offset);
    x = static_cast<int>(static_cast<double>(x) * ratio);
    y = static_cast<int>(static_cast<double>(y) * ratio);
    if (logger != nullptr) {
        logger->BAASInfo("Long Click (\t" + std::to_string(x) + ",\t" + std::to_string(y) + "\t) ");
    }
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
    if (control != nullptr && exit_previous && !exited_) {
        control->exit();
        exited_ = true;
    }
    control_method = "custom";
    control = std::move(custom_backend);
    init();
}

void BAASControl::set_control_method(
        const std::string& method,
        bool exit_previous
)
{
    if (available_methods.find(method) == available_methods.end()) {
        if (logger != nullptr) {
            logger->BAASCritical("Unsupported control method : [ " + method + " ]");
        }
        throw RequestHumanTakeOver("Unsupported control method: " + method);
    }

    if (method == control_method && control != nullptr) {
        if (logger != nullptr) {
            logger->BAASInfo("Control method is already set to : [ " + method + " ]");
        }
        return;
    }

    if (control != nullptr) {
        if (exit_previous && !exited_) {
            if (logger != nullptr) {
                logger->BAASInfo("Exiting current control method : [ " + control_method + " ]");
            }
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
    init();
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
            if (logger != nullptr) {
                logger->BAASError("Invalid offset type : " + std::to_string(type));
            }
            break;
    }
}

void BAASControl::exit()
{
    if (control != nullptr && !exited_) {
        control->exit();
        exited_ = true;
    }
}

void BAASControl::gen_click_log(
        int x,
        int y,
        int count,
        const std::string& description
)
{
    if (logger == nullptr) {
        return;
    }
    std::string t = std::to_string(x);
    std::string msg = "Click ( ";
    for (int i = 0; i < 4 - static_cast<int>(t.size()); ++i) {
        msg += " ";
    }
    msg += t + ", ";
    t = std::to_string(y);
    for (int i = 0; i < 4 - static_cast<int>(t.size()); ++i) {
        msg += " ";
    }
    msg += t + ")";
    if (!description.empty()) {
        msg += " @ " + description;
    }
    if (count > 1) {
        msg += " " + std::to_string(count) + " times ";
    }
    logger->BAASInfo(msg);
}

void BAASControl::gen_swipe_log(
        int x1,
        int y1,
        int x2,
        int y2,
        double duration
)
{
    if (logger == nullptr) {
        return;
    }
    std::string msg = "Swipe From ( ";
    std::string t = std::to_string(x1);
    for (int i = 0; i < 4 - static_cast<int>(t.size()); ++i) {
        msg += " ";
    }
    msg += t + ", ";
    t = std::to_string(y1);
    for (int i = 0; i < 4 - static_cast<int>(t.size()); ++i) {
        msg += " ";
    }
    msg += t + " ) --> ( ";
    t = std::to_string(x2);
    for (int i = 0; i < 4 - static_cast<int>(t.size()); ++i) {
        msg += " ";
    }
    msg += t + ", ";
    t = std::to_string(y2);
    for (int i = 0; i < 4 - static_cast<int>(t.size()); ++i) {
        msg += " ";
    }
    msg += t + " ) Duration : " + std::to_string(duration) + " s";
    logger->BAASInfo(msg);
}

BAAS_NAMESPACE_END
