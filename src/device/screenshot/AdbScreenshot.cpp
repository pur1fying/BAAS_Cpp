#include "device/screenshot/AdbScreenshot.h"

#include <cassert>
#include <string>
#include <utility>

#include <opencv2/imgcodecs.hpp>

#include "utils/BAASChronoUtil.h"

BAAS_NAMESPACE_BEGIN

AdbScreenshot::AdbScreenshot(BAASConnection* connection)
    : BaseScreenshot(connection)
{
}

void AdbScreenshot::init()
{
    if (logger != nullptr) {
        logger->hr("Screenshot Method AdbScreenshot");
    }
    const std::string ret = connection->adb_shell_bytes("echo 000");
    assert(ret == "000");
}

ScreenshotFrame AdbScreenshot::capture(
        FramePool& native_pool,
        const std::shared_ptr<FramePool>& canonical_pool,
        std::uint64_t frame_id
)
{
    std::lock_guard<std::mutex> lock(screenshot_mtx);
    std::string ret = connection->adb_shell_bytes("screencap -p");
    if (ret.size() < 500 && logger != nullptr) {
        logger->BAASWarn("Unexpected screenshot size : " + std::to_string(ret.size()));
    }
    if (ret.empty()) {
        return ScreenshotFrame{};
    }

    // Decode directly from the raw byte buffer into a pooled exclusive slot without an extra vector copy.
    const cv::Mat raw_buf(1, static_cast<int>(ret.size()), CV_8UC1, ret.data());
    cv::Mat slot = native_pool.acquire_any();
    cv::imdecode(raw_buf, cv::IMREAD_COLOR, &slot);
    return ScreenshotFrame::from_published(
            native_pool.publish(std::move(slot)),
            frame_id,
            BAASChronoUtil::getCurrentTimeMS(),
            canonical_pool
    );
}

void AdbScreenshot::screenshot(cv::Mat& img)
{
    std::lock_guard<std::mutex> lock(screenshot_mtx);
    std::string ret = connection->adb_shell_bytes("screencap -p");
    if (ret.size() < 500 && logger != nullptr) {
        logger->BAASWarn("Unexpected screenshot size : " + std::to_string(ret.size()));
    }
    if (ret.empty()) {
        img.release();
        return;
    }
    if (!img.empty() && img.u != nullptr && img.u->refcount > 1) {
        img.release();
    }
    const cv::Mat raw_buf(1, static_cast<int>(ret.size()), CV_8UC1, ret.data());
    cv::imdecode(raw_buf, cv::IMREAD_COLOR, &img);
}

void AdbScreenshot::exit()
{
    if (logger != nullptr) {
        logger->BAASInfo("Screenshot Method AdbScreenshot Exit");
    }
}

bool AdbScreenshot::is_lossy()
{
    return false;
}

BAAS_NAMESPACE_END
