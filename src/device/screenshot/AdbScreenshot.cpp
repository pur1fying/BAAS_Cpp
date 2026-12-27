#include "device/screenshot/AdbScreenshot.h"

#include <limits>
#include <string>
#include <utility>
#include <vector>

#include <opencv2/imgcodecs.hpp>

#include "BAASExceptions.h"
#include "log/BAASModuleLogger.h"
#include "utils/BAASChronoUtil.h"

BAAS_NAMESPACE_BEGIN

namespace {

const auto kLog = baas_get_logger("device.screenshot.adb");

// Legacy ADB shell PTY translates every LF (0x0A) into CRLF (0x0D 0x0A),
// turning the 8-byte PNG signature into this 10-byte sequence.
constexpr char kCrLfMangledPngSig[10] = {
        '\x89', 'P', 'N', 'G', '\r', '\r', '\n', '\x1a', '\r', '\n'
};

} // namespace

AdbScreenshot::AdbScreenshot(BAASConnection* connection)
    : BaseScreenshot(connection)
{
}

void AdbScreenshot::init()
{
    std::lock_guard<std::mutex> lock(screenshot_mtx);
    if (connection == nullptr) {
        throw ValueError("AdbScreenshot has null BAASConnection.");
    }
    BAAS_LOG_INFO(kLog, "screenshot.adb.init");
    const std::string ret = connection->adb_shell_bytes("echo 000");
    if (ret != "000") {
        throw ConnectionError("ADB screenshot probe failed: expected '000', got '" + ret + "'.");
    }
}

bool AdbScreenshot::decode_png_bytes(
        const std::string& raw_bytes,
        cv::Mat& dst
)
{
    if (raw_bytes.empty() ||
        raw_bytes.size() > static_cast<std::size_t>((std::numeric_limits<int>::max)())) {
        dst.release();
        return false;
    }

    // Preserve valid binary PNG bytes verbatim (never strip trailing 0x0A / 0x0D).
    // Only normalize CRLF if a legacy PTY explicitly mangled the PNG magic signature.
    if (raw_bytes.size() >= sizeof(kCrLfMangledPngSig) &&
        raw_bytes.compare(0, sizeof(kCrLfMangledPngSig), kCrLfMangledPngSig, sizeof(kCrLfMangledPngSig)) == 0) {
        std::vector<unsigned char> normalized;
        normalized.reserve(raw_bytes.size());
        for (std::size_t i = 0; i < raw_bytes.size(); ++i) {
            if (raw_bytes[i] == '\r' && i + 1 < raw_bytes.size() && raw_bytes[i + 1] == '\n') {
                continue;
            }
            normalized.push_back(static_cast<unsigned char>(raw_bytes[i]));
        }
        const cv::Mat norm_buf(1, static_cast<int>(normalized.size()), CV_8UC1, normalized.data());
        const cv::Mat decoded = cv::imdecode(norm_buf, cv::IMREAD_COLOR, &dst);
        if (decoded.empty()) {
            dst.release();
            return false;
        }
        return true;
    }

    const cv::Mat raw_buf(
            1,
            static_cast<int>(raw_bytes.size()),
            CV_8UC1,
            const_cast<char*>(raw_bytes.data())
    );
    const cv::Mat decoded = cv::imdecode(raw_buf, cv::IMREAD_COLOR, &dst);
    if (decoded.empty()) {
        dst.release();
        return false;
    }
    return true;
}

ScreenshotFrame AdbScreenshot::capture(
        FramePool& native_pool,
        const std::shared_ptr<FramePool>& canonical_pool,
        std::uint64_t frame_id
)
{
    std::lock_guard<std::mutex> lock(screenshot_mtx);
    if (connection == nullptr) {
        throw ValueError("AdbScreenshot has null BAASConnection.");
    }
    // Use raw binary shell output so trailing 0x0A / 0x0D bytes in PNG payloads are never stripped.
    const std::string ret = connection->adb_shell_raw_bytes("screencap -p");
    if (ret.size() < 500) {
        BAAS_LOG_WARN(kLog, "screenshot.adb.unexpected_size", "bytes", ret.size());
    }
    if (ret.empty()) {
        return ScreenshotFrame{};
    }

    cv::Mat slot = native_pool.acquire_any();
    if (!decode_png_bytes(ret, slot)) {
        BAAS_LOG_WARN(kLog, "screenshot.adb.decode_failed", "bytes", ret.size());
        return ScreenshotFrame{};
    }
    return ScreenshotFrame::from_published(
            native_pool.publish(std::move(slot)),
            frame_id,
            BAASChronoUtil::monotonic_ms(),
            canonical_pool
    );
}

void AdbScreenshot::screenshot(cv::Mat& img)
{
    std::lock_guard<std::mutex> lock(screenshot_mtx);
    if (connection == nullptr) {
        throw ValueError("AdbScreenshot has null BAASConnection.");
    }
    const std::string ret = connection->adb_shell_raw_bytes("screencap -p");
    if (ret.size() < 500) {
        BAAS_LOG_WARN(kLog, "screenshot.adb.unexpected_size", "bytes", ret.size());
    }
    if (ret.empty()) {
        img.release();
        return;
    }
    if (!img.empty() && img.u != nullptr && img.u->refcount > 1) {
        img.release();
    }
    if (!decode_png_bytes(ret, img)) {
        BAAS_LOG_WARN(kLog, "screenshot.adb.decode_failed", "bytes", ret.size());
        img.release();
    }
}

void AdbScreenshot::exit()
{
    std::lock_guard<std::mutex> lock(screenshot_mtx);
    BAAS_LOG_INFO(kLog, "screenshot.adb.exit");
}

bool AdbScreenshot::is_lossy()
{
    return false;
}

BAAS_NAMESPACE_END
