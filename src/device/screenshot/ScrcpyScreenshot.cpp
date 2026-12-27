#include "device/screenshot/ScrcpyScreenshot.h"

#include <utility>

#include "log/BAASModuleLogger.h"

BAAS_NAMESPACE_BEGIN

namespace {

const auto kLog = baas_get_logger("device.screenshot.scrcpy");

} // namespace

ScrcpyScreenshot::ScrcpyScreenshot(BAASConnection* connection)
    : BaseScreenshot(connection)
{
    client = BAASScrcpyClient::get_client(connection);
}

void ScrcpyScreenshot::init()
{
    std::shared_ptr<BAASScrcpyClient> local_client;
    {
        std::lock_guard<std::mutex> lock(screenshot_mtx);
        if (!client && connection != nullptr) {
            client = BAASScrcpyClient::get_client(connection);
        }
        local_client = client;
    }
    if (!local_client) {
        throw ScrcpyError("ScrcpyScreenshot has no client instance.");
    }
    BAAS_LOG_INFO(kLog, "screenshot.scrcpy.init");
    if (local_client->get_alive()) {
        BAAS_LOG_INFO(kLog, "screenshot.scrcpy.already_running");
    } else {
        BAAS_LOG_INFO(kLog, "screenshot.scrcpy.starting");
        if (!local_client->start()) {
            throw ScrcpyError("Failed to start Scrcpy client for screenshot.");
        }
    }
}

ScreenshotFrame ScrcpyScreenshot::capture(
        FramePool& native_pool,
        const std::shared_ptr<FramePool>& canonical_pool,
        std::uint64_t frame_id
)
{
    (void)native_pool;
    std::shared_ptr<BAASScrcpyClient> local_client;
    {
        std::lock_guard<std::mutex> lock(screenshot_mtx);
        local_client = client;
    }
    if (!local_client) {
        throw ScrcpyError("ScrcpyScreenshot has no client instance.");
    }
    return local_client->capture_frame(canonical_pool, frame_id);
}

void ScrcpyScreenshot::screenshot(cv::Mat& img)
{
    std::shared_ptr<BAASScrcpyClient> local_client;
    {
        std::lock_guard<std::mutex> lock(screenshot_mtx);
        local_client = client;
    }
    if (!local_client) {
        throw ScrcpyError("ScrcpyScreenshot has no client instance.");
    }
    local_client->screenshot(img);
}

void ScrcpyScreenshot::exit()
{
    BAAS_LOG_INFO(kLog, "screenshot.scrcpy.exit");
    std::shared_ptr<BAASScrcpyClient> local_client;
    {
        std::lock_guard<std::mutex> lock(screenshot_mtx);
        local_client = std::move(client);
    }
    BAASScrcpyClient::try_release_client(local_client);
}

// H.264 is a lossy compression method
bool ScrcpyScreenshot::is_lossy()
{
    return true;
}

BAAS_NAMESPACE_END
