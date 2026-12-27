#include "device/screenshot/BAASScreenshot.h"

#include <algorithm>
#include <cmath>
#include <limits>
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
#include "log/BAASModuleLogger.h"
#include "utils/BAASChronoUtil.h"

BAAS_NAMESPACE_BEGIN

namespace {

const auto kLog = baas_get_logger("device.screenshot");

} // namespace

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
      last_screenshot_time(BAASChronoUtil::monotonic_ms())
{
    if (connection == nullptr) {
        throw ValueError("BAASScreenshot received null BAASConnection pointer.");
    }
    BAAS_LOG_DEBUG(kLog, "screenshot.available_methods", "count", available_methods.size());
    set_screenshot_method(method);
    set_interval(initial_interval);
}

BAASScreenshot::BAASScreenshot(
        std::unique_ptr<BaseScreenshot> custom_backend,
        double initial_interval
)
    : last_screenshot_time(BAASChronoUtil::monotonic_ms())
{
    set_backend(std::move(custom_backend), false);
    set_interval(initial_interval);
}

BAASScreenshot::~BAASScreenshot()
{
    std::lock_guard<std::mutex> lock(screenshot_mutex_);
    if (screenshot_instance != nullptr && !exited_) {
        try {
            screenshot_instance->exit();
        } catch (...) {
        }
        exited_ = true;
    }
}

void BAASScreenshot::init_locked()
{
    if (!screenshot_instance) {
        throw RuntimeError("BAASScreenshot has no active screenshot backend.");
    }
    try {
        screenshot_instance->init();
        exited_ = false;
    } catch (...) {
        screenshot_instance.reset();
        screenshot_method.clear();
        exited_ = true;
        throw;
    }
}

void BAASScreenshot::exit_locked()
{
    if (screenshot_instance != nullptr && !exited_) {
        screenshot_instance->exit();
        exited_ = true;
    }
}

void BAASScreenshot::init()
{
    std::lock_guard<std::mutex> lock(screenshot_mutex_);
    init_locked();
}

ScreenshotFrame BAASScreenshot::capture()
{
    std::lock_guard<std::mutex> lock(screenshot_mutex_);
    if (!screenshot_instance) {
        throw RuntimeError("BAASScreenshot has no active screenshot backend.");
    }
    ensure_interval();
    const std::uint64_t fid = next_frame_id_.fetch_add(1, std::memory_order_relaxed);
    ScreenshotFrame frame = screenshot_instance->capture(native_pool_, canonical_pool_, fid);
    last_screenshot_time.store(BAASChronoUtil::monotonic_ms(), std::memory_order_release);
    return frame;
}

ScreenshotFrame BAASScreenshot::immediate_capture()
{
    std::lock_guard<std::mutex> lock(screenshot_mutex_);
    if (!screenshot_instance) {
        throw RuntimeError("BAASScreenshot has no active screenshot backend.");
    }
    const std::uint64_t fid = next_frame_id_.fetch_add(1, std::memory_order_relaxed);
    return screenshot_instance->capture(native_pool_, canonical_pool_, fid);
}

void BAASScreenshot::screenshot(cv::Mat& img)
{
    const ScreenshotFrame frame = capture();
    img = frame.empty() ? cv::Mat() : frame.native().clone();
}

void BAASScreenshot::immediate_screenshot(cv::Mat& img)
{
    const ScreenshotFrame frame = immediate_capture();
    img = frame.empty() ? cv::Mat() : frame.native().clone();
}

void BAASScreenshot::ensure_interval() const
{
    const int interval_ms = interval.load(std::memory_order_acquire);
    if (interval_ms <= 0) {
        return;
    }
    const std::int64_t current_time = BAASChronoUtil::monotonic_ms();
    const std::int64_t last_time = last_screenshot_time.load(std::memory_order_acquire);
    const std::int64_t elapsed = current_time - last_time;
    const std::int64_t remaining = static_cast<std::int64_t>(interval_ms) - elapsed;
    if (remaining > 0) {
        const std::int64_t capped = (std::min)(
                remaining,
                static_cast<std::int64_t>((std::numeric_limits<int>::max)())
        );
        BAASChronoUtil::sleepMS(static_cast<int>(capped));
    }
}

void BAASScreenshot::set_interval(double value) noexcept
{
    constexpr int kDefaultIntervalMs = 300;
    constexpr double kMaxIntervalMs = 3600000.0;
    if (!std::isfinite(value) || value < 0.0) {
        interval.store(kDefaultIntervalMs, std::memory_order_release);
        return;
    }
    const double scaled_ms = value * 1000.0;
    if (!std::isfinite(scaled_ms)) {
        interval.store(kDefaultIntervalMs, std::memory_order_release);
        return;
    }
    const double clamped_ms = (std::min)(scaled_ms, kMaxIntervalMs);
    interval.store(static_cast<int>(std::llround(clamped_ms)), std::memory_order_release);
}

void BAASScreenshot::set_native_pool_capacity(std::size_t max_idle_buffers)
{
    native_pool_.set_max_idle(max_idle_buffers);
}

void BAASScreenshot::set_canonical_pool_capacity(std::size_t max_idle_buffers)
{
    if (canonical_pool_ != nullptr) {
        canonical_pool_->set_max_idle(max_idle_buffers);
    }
}

void BAASScreenshot::exit()
{
    std::lock_guard<std::mutex> lock(screenshot_mutex_);
    exit_locked();
}

bool BAASScreenshot::is_lossy()
{
    std::lock_guard<std::mutex> lock(screenshot_mutex_);
    if (!screenshot_instance) {
        throw RuntimeError("BAASScreenshot has no active screenshot backend.");
    }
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
    std::lock_guard<std::mutex> lock(screenshot_mutex_);
    if (screenshot_instance != nullptr) {
        if (exit_previous && !exited_) {
            screenshot_instance->exit();
            exited_ = true;
        }
        screenshot_instance.reset();
        screenshot_method.clear();
    }
    screenshot_method = "custom";
    screenshot_instance = std::move(custom_backend);
    init_locked();
}

void BAASScreenshot::set_screenshot_method(
        const std::string& method,
        bool exit_previous
)
{
    if (available_methods.find(method) == available_methods.end()) {
        BAAS_LOG_CRIT(kLog, "screenshot.unsupported_method", "method", method);
        throw RequestHumanTakeOver("Unsupported screenshot method: " + method);
    }

    std::lock_guard<std::mutex> lock(screenshot_mutex_);
    if (method == screenshot_method && screenshot_instance != nullptr && !exited_) {
        BAAS_LOG_WARN(kLog, "screenshot.method_unchanged", "method", method);
        return;
    }

    if (screenshot_instance != nullptr) {
        if (exit_previous && !exited_) {
            BAAS_LOG_INFO(kLog, "screenshot.method_exit", "method", screenshot_method);
            screenshot_instance->exit();
            exited_ = true;
        }
        screenshot_instance.reset();
        screenshot_method.clear();
    }

    BAAS_LOG_INFO(kLog, "screenshot.method_set", "method", method);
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
    init_locked();
}

double BAASScreenshot::get_screen_ratio()
{
    constexpr double benchmark = 1280.0;
    const ScreenshotFrame frame = capture();
    const int width = frame.native_width();
    const int height = frame.native_height();
    BAAS_LOG_INFO(kLog, "screenshot.size", "width", width, "height", height);
    const double long_edge = static_cast<double>((std::max)(width, height));
    const double short_edge = static_cast<double>((std::min)(width, height));
    constexpr double ls_ratio = 9.0 / 16.0;
    if (long_edge <= 0.0 || std::abs((short_edge / long_edge) - ls_ratio) > 1e-3) {
        BAAS_LOG_WARN(kLog, "screenshot.ratio_not_16_9", "width", width, "height", height);
        throw RequestHumanTakeOver("Screen ratio incorrect");
    }
    const double ratio = long_edge / benchmark;
    BAAS_LOG_INFO(kLog, "screenshot.ratio", "ratio", ratio);
    return ratio;
}

BAAS_NAMESPACE_END
