#ifndef BAAS_CPP_DEVICE_SCREENSHOT_ADBSCREENSHOT_H_
#define BAAS_CPP_DEVICE_SCREENSHOT_ADBSCREENSHOT_H_

#include <cstdint>
#include <memory>

#include "device/screenshot/BaseScreenshot.h"

BAAS_NAMESPACE_BEGIN

class AdbScreenshot : public BaseScreenshot {
public:
    explicit AdbScreenshot(BAASConnection* connection);

    ~AdbScreenshot() override = default;

    void init() override;

    [[nodiscard]] ScreenshotFrame capture(
            FramePool& native_pool,
            const std::shared_ptr<FramePool>& canonical_pool,
            std::uint64_t frame_id
    ) override;

    void screenshot(cv::Mat& img) override;

    void exit() override;

    bool is_lossy() override;
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_DEVICE_SCREENSHOT_ADBSCREENSHOT_H_
