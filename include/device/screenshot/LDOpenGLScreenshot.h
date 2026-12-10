#ifndef BAAS_CPP_DEVICE_SCREENSHOT_LDOPENGLSCREENSHOT_H_
#define BAAS_CPP_DEVICE_SCREENSHOT_LDOPENGLSCREENSHOT_H_

#ifdef _WIN32

#include <cstdint>
#include <memory>

#include "device/BAASLdopengl.h"
#include "device/screenshot/BaseScreenshot.h"

BAAS_NAMESPACE_BEGIN

class LDOpenGLScreenshot : public BaseScreenshot {
public:
    explicit LDOpenGLScreenshot(BAASConnection* connection);

    ~LDOpenGLScreenshot() override = default;

    void init() override;

    [[nodiscard]] ScreenshotFrame capture(
            FramePool& native_pool,
            const std::shared_ptr<FramePool>& canonical_pool,
            std::uint64_t frame_id
    ) override;

    void screenshot(cv::Mat& output) override;

    void exit() override;

    bool is_lossy() override;

private:
    std::shared_ptr<BAASLdopengl> ldopengl_connection;
    int instance_id = -1;
};

BAAS_NAMESPACE_END

#endif // _WIN32

#endif // BAAS_CPP_DEVICE_SCREENSHOT_LDOPENGLSCREENSHOT_H_
