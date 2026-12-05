#ifndef BAAS_CPP_DEVICE_SCREENSHOT_BAASSCREENSHOT_H_
#define BAAS_CPP_DEVICE_SCREENSHOT_BAASSCREENSHOT_H_

#include <memory>
#include <set>
#include <string>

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
            BAASLogger* explicit_logger = nullptr,
            double interval = 0.3
    );

    ~BAASScreenshot();

    BAASScreenshot(const BAASScreenshot&) = delete;
    BAASScreenshot& operator=(const BAASScreenshot&) = delete;

    void init();

    void set_interval(double value) noexcept;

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
        return interval;
    }

private:
    std::unique_ptr<BaseScreenshot> screenshot_instance;
    std::string screenshot_method;
    BAASConnection* connection = nullptr;
    BAASLogger* logger = nullptr;
    int interval = 300;
    long long last_screenshot_time = 0;
    bool exited_ = true;

    static const std::set<std::string> available_methods;
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_DEVICE_SCREENSHOT_BAASSCREENSHOT_H_
