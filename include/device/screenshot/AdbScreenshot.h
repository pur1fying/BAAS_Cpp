#ifndef BAAS_CPP_DEVICE_SCREENSHOT_ADBSCREENSHOT_H_
#define BAAS_CPP_DEVICE_SCREENSHOT_ADBSCREENSHOT_H_

#include <cstdint>
#include <memory>
#include <string>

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

    // Decode raw PNG payload bytes (preserving exact binary bytes including trailing 0x0A/0x0D).
    [[nodiscard]] static bool decode_png_bytes(
            const std::string& raw_bytes,
            cv::Mat& dst
    );
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_DEVICE_SCREENSHOT_ADBSCREENSHOT_H_
