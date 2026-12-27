#include "device/screenshot/NemuScreenshot.h"

#ifdef _WIN32

#include <utility>

#include "BAASExceptions.h"
#include "log/BAASModuleLogger.h"
#include "utils/BAASChronoUtil.h"

BAAS_NAMESPACE_BEGIN

namespace {

const auto kLog = baas_get_logger("device.screenshot.nemu");

} // namespace

NemuScreenshot::NemuScreenshot(BAASConnection* connection)
    : BaseScreenshot(connection)
{
}

void NemuScreenshot::init()
{
    std::lock_guard<std::mutex> lock(screenshot_mtx);
    if (connection == nullptr) {
        throw ValueError("NemuScreenshot has null BAASConnection.");
    }
    BAAS_LOG_INFO(kLog, "screenshot.nemu.init");
    nemu_connection = BAASNemu::get_instance(connection);
}

ScreenshotFrame NemuScreenshot::capture(
        FramePool& native_pool,
        const std::shared_ptr<FramePool>& canonical_pool,
        std::uint64_t frame_id
)
{
    std::lock_guard<std::mutex> lock(screenshot_mtx);
    if (!nemu_connection) {
        throw RuntimeError("NemuScreenshot is not initialized.");
    }
    const auto [width, height] = nemu_connection->get_screen_resolution();
    cv::Mat slot = (width > 0 && height > 0)
            ? native_pool.acquire(height, width, CV_8UC3)
            : native_pool.acquire_any();
    nemu_connection->screenshot_into(slot);
    return ScreenshotFrame::from_published(
            native_pool.publish(std::move(slot)),
            frame_id,
            BAASChronoUtil::monotonic_ms(),
            canonical_pool
    );
}

void NemuScreenshot::screenshot(cv::Mat& output)
{
    std::lock_guard<std::mutex> lock(screenshot_mtx);
    if (!nemu_connection) {
        throw RuntimeError("NemuScreenshot is not initialized.");
    }
    if (!output.empty() && output.u != nullptr && output.u->refcount > 1) {
        output.release();
    }
    nemu_connection->screenshot_into(output);
}

void NemuScreenshot::exit()
{
    std::lock_guard<std::mutex> lock(screenshot_mtx);
    BAAS_LOG_INFO(kLog, "screenshot.nemu.exit");
    // Release shared ownership; BAASNemu disconnects automatically once all holders drop it.
    nemu_connection.reset();
}

bool NemuScreenshot::is_lossy()
{
    return false;
}

BAAS_NAMESPACE_END

#endif // _WIN32
