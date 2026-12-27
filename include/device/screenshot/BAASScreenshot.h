#ifndef BAAS_CPP_DEVICE_SCREENSHOT_BAASSCREENSHOT_H_
#define BAAS_CPP_DEVICE_SCREENSHOT_BAASSCREENSHOT_H_

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <set>
#include <string>

#include "ScreenshotFrame.h"
#include "device/screenshot/BaseScreenshot.h"

BAAS_NAMESPACE_BEGIN

class BAASScreenshot {
public:
    BAASScreenshot(
            const std::string& method,
            BAASConnection* connection,
            double interval = 0.3
    );

    BAASScreenshot(
            std::unique_ptr<BaseScreenshot> custom_backend,
            double interval = 0.3
    );

    ~BAASScreenshot();

    BAASScreenshot(const BAASScreenshot&) = delete;
    BAASScreenshot& operator=(const BAASScreenshot&) = delete;

    void init();

    void set_interval(double value) noexcept;

    [[nodiscard]] ScreenshotFrame capture();

    [[nodiscard]] ScreenshotFrame immediate_capture();

    void screenshot(cv::Mat& img);

    void immediate_screenshot(cv::Mat& img);

    void ensure_interval() const;

    void exit();

    bool is_lossy();

    void set_screenshot_method(
            const std::string& method,
            bool exit_previous = true
    );

    void set_backend(
            std::unique_ptr<BaseScreenshot> custom_backend,
            bool exit_previous = true
    );

    double get_screen_ratio();

    [[nodiscard]] inline int get_interval() const noexcept
    {
        return interval.load(std::memory_order_acquire);
    }

    [[nodiscard]] inline const FramePool& native_pool() const noexcept
    {
        return native_pool_;
    }

    [[nodiscard]] inline const FramePool& canonical_pool() const noexcept
    {
        return *canonical_pool_;
    }

    void set_native_pool_capacity(std::size_t max_idle_buffers);

    void set_canonical_pool_capacity(std::size_t max_idle_buffers);

private:
    void init_locked();

    void exit_locked();

    mutable std::mutex screenshot_mutex_;
    std::unique_ptr<BaseScreenshot> screenshot_instance;
    std::string screenshot_method;
    BAASConnection* connection = nullptr;
    std::atomic<int> interval{300};
    std::atomic<std::int64_t> last_screenshot_time{0};
    bool exited_ = true;

    FramePool native_pool_{4};
    std::shared_ptr<FramePool> canonical_pool_{std::make_shared<FramePool>(4)};
    std::atomic<std::uint64_t> next_frame_id_{1};

    static const std::set<std::string> available_methods;
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_DEVICE_SCREENSHOT_BAASSCREENSHOT_H_
