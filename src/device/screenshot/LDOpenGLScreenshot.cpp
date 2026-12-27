#include "device/screenshot/LDOpenGLScreenshot.h"

#ifdef _WIN32

#include <utility>

#include "BAASExceptions.h"
#include "utils/BAASChronoUtil.h"

BAAS_NAMESPACE_BEGIN

LDOpenGLScreenshot::LDOpenGLScreenshot(BAASConnection* connection)
    : BaseScreenshot(connection)
{
}

void LDOpenGLScreenshot::init()
{
    std::lock_guard<std::mutex> lock(screenshot_mtx);
    if (connection == nullptr) {
        throw ValueError("LDOpenGLScreenshot has null BAASConnection.");
    }
    ldopengl_connection = BAASLdopengl::get_instance(connection);
    instance_id = ldopengl_connection->get_instance_id();
}

ScreenshotFrame LDOpenGLScreenshot::capture(
        FramePool& native_pool,
        const std::shared_ptr<FramePool>& canonical_pool,
        std::uint64_t frame_id
)
{
    std::lock_guard<std::mutex> lock(screenshot_mtx);
    if (!ldopengl_connection) {
        throw RuntimeError("LDOpenGLScreenshot is not initialized.");
    }
    // BAASLdopengl::resolution stores {height, width}.
    const auto [rows, cols] = ldopengl_connection->get_screen_resolution();
    cv::Mat slot = (rows > 0 && cols > 0)
            ? native_pool.acquire(rows, cols, CV_8UC3)
            : native_pool.acquire_any();
    ldopengl_connection->screenshot(slot);
    return ScreenshotFrame::from_published(
            native_pool.publish(std::move(slot)),
            frame_id,
            BAASChronoUtil::monotonic_ms(),
            canonical_pool
    );
}

void LDOpenGLScreenshot::screenshot(cv::Mat& output)
{
    std::lock_guard<std::mutex> lock(screenshot_mtx);
    if (!ldopengl_connection) {
        throw RuntimeError("LDOpenGLScreenshot is not initialized.");
    }
    if (!output.empty() && output.u != nullptr && output.u->refcount > 1) {
        output.release();
    }
    ldopengl_connection->screenshot(output);
}

void LDOpenGLScreenshot::exit()
{
    std::lock_guard<std::mutex> lock(screenshot_mtx);
    ldopengl_connection.reset();
    if (instance_id >= 0) {
        BAASLdopengl::release(instance_id);
        instance_id = -1;
    }
}

bool LDOpenGLScreenshot::is_lossy()
{
    return false;
}

BAAS_NAMESPACE_END

#endif // _WIN32
