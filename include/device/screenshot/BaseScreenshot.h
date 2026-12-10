#ifndef BAAS_CPP_DEVICE_SCREENSHOT_BASESCREENSHOT_H_
#define BAAS_CPP_DEVICE_SCREENSHOT_BASESCREENSHOT_H_

#include <cstdint>
#include <memory>
#include <mutex>

#include <opencv2/core/mat.hpp>

#include "ScreenshotFrame.h"
#include "device/BAASConnection.h"

BAAS_NAMESPACE_BEGIN

class BaseScreenshot {
public:
    explicit BaseScreenshot(BAASConnection* connection);

    virtual ~BaseScreenshot() = default;

    virtual void init();

    [[nodiscard]] virtual ScreenshotFrame capture(
            FramePool& native_pool,
            const std::shared_ptr<FramePool>& canonical_pool,
            std::uint64_t frame_id
    );

    virtual void screenshot(cv::Mat& img);

    virtual void exit();

    virtual bool is_lossy();

protected:
    BAASConnection* connection = nullptr;
    std::mutex screenshot_mtx;
    BAASLogger* logger = nullptr;
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_DEVICE_SCREENSHOT_BASESCREENSHOT_H_
