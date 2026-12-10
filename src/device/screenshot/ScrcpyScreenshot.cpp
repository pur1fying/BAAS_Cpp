#include "device/screenshot/ScrcpyScreenshot.h"

BAAS_NAMESPACE_BEGIN

ScrcpyScreenshot::ScrcpyScreenshot(BAASConnection* connection)
    : BaseScreenshot(connection)
{
    client = BAASScrcpyClient::get_client(connection);
}

void ScrcpyScreenshot::init()
{
    if (logger != nullptr) {
        logger->hr("Screenshot Method ScrcpyScreenshot init.");
    }
    if (client->get_alive()) {
        if (logger != nullptr) {
            logger->BAASInfo("Scrcpy loop already started.");
        }
    } else {
        if (logger != nullptr) {
            logger->BAASInfo("Start Scrcpy loop.");
        }
        client->start();
    }
}

ScreenshotFrame ScrcpyScreenshot::capture(
        FramePool& native_pool,
        const std::shared_ptr<FramePool>& canonical_pool,
        std::uint64_t frame_id
)
{
    (void)native_pool;
    std::lock_guard<std::mutex> lock(screenshot_mtx);
    return client->capture_frame(canonical_pool, frame_id);
}

void ScrcpyScreenshot::screenshot(cv::Mat& img)
{
    std::lock_guard<std::mutex> lock(screenshot_mtx);
    client->screenshot(img);
}

void ScrcpyScreenshot::exit()
{
    if (logger != nullptr) {
        logger->BAASInfo("ScrcpyScreenshot exit.");
    }
    BAASScrcpyClient::try_release_client(client);
}

// H.264 is a lossy compression method
bool ScrcpyScreenshot::is_lossy()
{
    return true;
}

BAAS_NAMESPACE_END
