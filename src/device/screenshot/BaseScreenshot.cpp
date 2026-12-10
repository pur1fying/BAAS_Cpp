#include "device/screenshot/BaseScreenshot.h"

#include <utility>

#include "BAASExceptions.h"
#include "BAASGlobals.h"
#include "utils/BAASChronoUtil.h"

BAAS_NAMESPACE_BEGIN

BaseScreenshot::BaseScreenshot(BAASConnection* conn)
    : connection(conn),
      logger(conn != nullptr ? conn->get_logger() : BAASGlobalLogger)
{
}

void BaseScreenshot::init()
{
    throw RuntimeError("Base screenshot class init function should not be called.");
}

ScreenshotFrame BaseScreenshot::capture(
        FramePool& native_pool,
        const std::shared_ptr<FramePool>& canonical_pool,
        std::uint64_t frame_id
)
{
    cv::Mat slot = native_pool.acquire_any();
    screenshot(slot);
    return ScreenshotFrame::from_published(
            native_pool.publish(std::move(slot)),
            frame_id,
            BAASChronoUtil::getCurrentTimeMS(),
            canonical_pool
    );
}

void BaseScreenshot::screenshot(cv::Mat& img)
{
    (void)img;
    throw RuntimeError("Base screenshot class screenshot function should not be called.");
}

void BaseScreenshot::exit()
{
    throw RuntimeError("Base screenshot class exit function should not be called.");
}

bool BaseScreenshot::is_lossy()
{
    throw RuntimeError("Base screenshot class is_lossy function should not be called.");
}

BAAS_NAMESPACE_END
