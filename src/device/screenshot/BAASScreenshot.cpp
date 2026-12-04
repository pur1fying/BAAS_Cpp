#include "device/screenshot/BAASScreenshot.h"

#include <algorithm>
#include <cassert>
#include <cmath>
#include <utility>

#include "BAASExceptions.h"
#include "BAASGlobals.h"
#include "device/screenshot/AdbScreenshot.h"
#ifdef BAAS_DEVICE_ENABLE_SCRCPY
#include "device/screenshot/ScrcpyScreenshot.h"
#endif
#ifdef _WIN32
#include "device/screenshot/LDOpenGLScreenshot.h"
#include "device/screenshot/NemuScreenshot.h"
#endif // _WIN32
#include "utils/BAASChronoUtil.h"

BAAS_NAMESPACE_BEGIN

const std::set<std::string> BAASScreenshot::available_methods = {
#ifdef BAAS_DEVICE_ENABLE_SCRCPY
        "scrcpy",
#endif
        "adb"
#ifdef _WIN32
        ,
        "nemu",
        "ldopengl"
#endif // _WIN32
};

BAASScreenshot::BAASScreenshot(
        const std::string& method,
        BAASConnection* conn,
        double initial_interval
)
    : connection(conn),
      logger(conn != nullptr ? conn->get_logger() : BAASGlobalLogger),
      last_screenshot_time(BAASChronoUtil::getCurrentTimeMS())
{
    assert(connection != nullptr);
    if (logger != nullptr) {
        logger->BAASInfo("Available screenshot methods : ");
        int cnt = 0;
        for (const auto& m : available_methods) {
            logger->BAASInfo(std::to_string(++cnt) + " : " + m);
        }
    }
    set_screenshot_method(method);
    set_interval(initial_interval);
}

BAASScreenshot::BAASScreenshot(
        std::unique_ptr<BaseScreenshot> custom_backend,
        BAASLogger* explicit_logger,
        double initial_interval
)
    : logger(explicit_logger != nullptr ? explicit_logger : BAASGlobalLogger),
      last_screenshot_time(BAASChronoUtil::getCurrentTimeMS())
{
    set_backend(std::move(custom_backend), false);
    set_interval(initial_interval);
}

BAASScreenshot::~BAASScreenshot()
{
    if (screenshot_instance != nullptr && !exited_) {
        try {
            screenshot_instance->exit();
        } catch (...) {
        }
        exited_ = true;
    }
}

void BAASScreenshot::init()
{
    screenshot_instance->init();
    exited_ = false;
}

void BAASScreenshot::screenshot(cv::Mat& img)
{
    ensure_interval();
    screenshot_instance->screenshot(img);
    last_screenshot_time = BAASChronoUtil::getCurrentTimeMS();
}

void BAASScreenshot::immediate_screenshot(cv::Mat& img)
{
    screenshot_instance->screenshot(img);
}

void BAASScreenshot::ensure_interval() const
{
    const long long current_time = BAASChronoUtil::getCurrentTimeMS();
    const int difference = interval - static_cast<int>(current_time - last_screenshot_time);
    if (difference > 0) {
        BAASChronoUtil::sleepMS(difference);
    }
}

void BAASScreenshot::set_interval(double value) noexcept
{
    interval = static_cast<int>(value * 1000.0);
    if (interval < 0) {
        if (logger != nullptr) {
            logger->BAASWarn("Interval should be positive, set to default value 0.3");
        }
        interval = 300;
    }
    if (logger != nullptr) {
        logger->BAASInfo("Screenshot interval set to " + std::to_string(interval) + "ms");
    }
}

void BAASScreenshot::exit()
{
    if (screenshot_instance != nullptr && !exited_) {
        screenshot_instance->exit();
        exited_ = true;
    }
}

bool BAASScreenshot::is_lossy()
{
    return screenshot_instance->is_lossy();
}

void BAASScreenshot::set_backend(
        std::unique_ptr<BaseScreenshot> custom_backend,
        bool exit_previous
)
{
    if (!custom_backend) {
        throw ValueError("BAASScreenshot::set_backend received null backend.");
    }
    if (screenshot_instance != nullptr && exit_previous && !exited_) {
        screenshot_instance->exit();
        exited_ = true;
    }
    screenshot_method = "custom";
    screenshot_instance = std::move(custom_backend);
    init();
}

void BAASScreenshot::set_screenshot_method(
        const std::string& method,
        bool exit_previous
)
{
    if (available_methods.find(method) == available_methods.end()) {
        if (logger != nullptr) {
            logger->BAASCritical("Unsupported screenshot method : [ " + method + " ]");
        }
        throw RequestHumanTakeOver("Unsupported screenshot method: " + method);
    }

    if (method == screenshot_method && screenshot_instance != nullptr) {
        if (logger != nullptr) {
            logger->BAASWarn("Screenshot method already set to " + method);
        }
        return;
    }

    if (screenshot_instance != nullptr) {
        if (exit_previous && !exited_) {
            if (logger != nullptr) {
                logger->BAASInfo("Exiting current screenshot method : [" + screenshot_method + "]");
            }
            screenshot_instance->exit();
            exited_ = true;
        }
        screenshot_instance.reset();
    }

    if (logger != nullptr) {
        logger->BAASInfo("Screenshot method : [ " + method + " ]");
    }
    screenshot_method = method;
    if (method == "adb") {
        screenshot_instance = std::make_unique<AdbScreenshot>(connection);
    }
#ifdef BAAS_DEVICE_ENABLE_SCRCPY
    else if (method == "scrcpy") {
        screenshot_instance = std::make_unique<ScrcpyScreenshot>(connection);
    }
#endif
#ifdef _WIN32
    else if (method == "nemu") {
        screenshot_instance = std::make_unique<NemuScreenshot>(connection);
    } else if (method == "ldopengl") {
        screenshot_instance = std::make_unique<LDOpenGLScreenshot>(connection);
    }
#endif // _WIN32
    init();
}

double BAASScreenshot::get_screen_ratio()
{
    constexpr double benchmark = 1280.0;
    cv::Mat img;
    screenshot(img);
    if (logger != nullptr) {
        logger->BAASInfo("Screenshot size : " + std::to_string(img.cols) + "x" + std::to_string(img.rows));
    }
    const double long_edge = static_cast<double>((std::max)(img.cols, img.rows));
    const double short_edge = static_cast<double>((std::min)(img.cols, img.rows));
    constexpr double ls_ratio = 9.0 / 16.0;
    if (long_edge <= 0.0 || std::abs((short_edge / long_edge) - ls_ratio) > 1e-3) {
        if (logger != nullptr) {
            logger->BAASWarn("Screen ratio is not 16:9");
        }
        throw RequestHumanTakeOver("Screen ratio incorrect");
    }
    const double ratio = long_edge / benchmark;
    if (logger != nullptr) {
        logger->BAASInfo("Screen ratio : " + std::to_string(ratio));
    }
    return ratio;
}

BAAS_NAMESPACE_END
