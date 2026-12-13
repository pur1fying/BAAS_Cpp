#include "ScreenshotFrame.h"

#include <algorithm>
#include <cmath>
#include <utility>

#include <opencv2/imgproc.hpp>

#include "BAASExceptions.h"
#include "utils/BAASImageUtil.h"

BAAS_NAMESPACE_BEGIN

namespace {

constexpr int kCanonicalLongEdge = 1280;

[[nodiscard]] bool is_exclusively_owned_contiguous(const cv::Mat& mat) noexcept
{
    if (mat.empty() || !mat.isContinuous()) {
        return false;
    }
    return mat.u == nullptr || mat.u->refcount == 1;
}

struct PooledMatHolder {
    cv::Mat buffer;
    std::weak_ptr<void> recycle_state;
    void (*recycle_fn)(void*, cv::Mat&&) = nullptr;

    PooledMatHolder(
            cv::Mat&& mat,
            std::weak_ptr<void> state,
            void (*fn)(void*, cv::Mat&&)
    )
        : buffer(std::move(mat)),
          recycle_state(std::move(state)),
          recycle_fn(fn)
    {
    }

    ~PooledMatHolder()
    {
        if (recycle_fn == nullptr || buffer.empty()) {
            return;
        }
        if (auto locked = recycle_state.lock()) {
            recycle_fn(locked.get(), std::move(buffer));
        }
    }
};

} // namespace

void FramePool::State::recycle(cv::Mat&& mat)
{
    if (mat.empty() || !is_exclusively_owned_contiguous(mat)) {
        return;
    }
    std::lock_guard<std::mutex> lock(mutex);
    if (idle.size() >= max_idle) {
        return;
    }
    idle.push_back(std::move(mat));
}

FramePool::FramePool(std::size_t max_idle_buffers)
    : state_(std::make_shared<State>())
{
    state_->max_idle = (std::max)(std::size_t(1), max_idle_buffers);
}

cv::Mat FramePool::acquire(
        int rows,
        int cols,
        int type
)
{
    if (rows <= 0 || cols <= 0) {
        return cv::Mat();
    }
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        for (auto it = state_->idle.begin(); it != state_->idle.end(); ++it) {
            if (it->rows == rows && it->cols == cols && it->type() == type &&
                is_exclusively_owned_contiguous(*it)) {
                cv::Mat reused = std::move(*it);
                state_->idle.erase(it);
                return reused;
            }
        }
        // Drop stale mismatched buffers so resolution changes do not pin old memory.
        state_->idle.clear();
    }
    return cv::Mat(rows, cols, type);
}

cv::Mat FramePool::acquire_any()
{
    std::lock_guard<std::mutex> lock(state_->mutex);
    while (!state_->idle.empty()) {
        cv::Mat candidate = std::move(state_->idle.back());
        state_->idle.pop_back();
        if (is_exclusively_owned_contiguous(candidate)) {
            return candidate;
        }
    }
    return cv::Mat();
}

std::shared_ptr<const cv::Mat> FramePool::publish(cv::Mat&& buffer)
{
    if (buffer.empty()) {
        return nullptr;
    }
    if (!buffer.isContinuous()) {
        buffer = buffer.clone();
    }
    auto recycle_thunk = [](void* raw_state, cv::Mat&& mat) {
        static_cast<State*>(raw_state)->recycle(std::move(mat));
    };
    auto holder = std::make_shared<PooledMatHolder>(
            std::move(buffer),
            std::weak_ptr<void>(state_),
            recycle_thunk
    );
    return std::shared_ptr<const cv::Mat>(holder, &holder->buffer);
}

std::size_t FramePool::idle_count() const
{
    std::lock_guard<std::mutex> lock(state_->mutex);
    return state_->idle.size();
}

std::size_t FramePool::max_idle() const
{
    std::lock_guard<std::mutex> lock(state_->mutex);
    return state_->max_idle;
}

void FramePool::set_max_idle(std::size_t max_idle_buffers)
{
    std::lock_guard<std::mutex> lock(state_->mutex);
    state_->max_idle = (std::max)(std::size_t(1), max_idle_buffers);
    if (state_->idle.size() > state_->max_idle) {
        state_->idle.resize(state_->max_idle);
    }
}

void FramePool::clear()
{
    std::lock_guard<std::mutex> lock(state_->mutex);
    state_->idle.clear();
}

const cv::Mat& ScreenshotFrame::empty_mat() noexcept
{
    static const cv::Mat kEmpty;
    return kEmpty;
}

ScreenshotFrame ScreenshotFrame::from_published(
        std::shared_ptr<const cv::Mat> native_owner,
        std::uint64_t frame_id,
        long long timestamp_ms,
        std::shared_ptr<FramePool> canonical_pool
)
{
    if (!native_owner || native_owner->empty()) {
        return ScreenshotFrame{};
    }
    auto payload = std::make_shared<Payload>();
    const int long_edge = (std::max)(native_owner->cols, native_owner->rows);
    payload->native_owner = std::move(native_owner);
    payload->frame_id = frame_id;
    payload->timestamp_ms = timestamp_ms;
    payload->screen_ratio = long_edge > 0
            ? static_cast<double>(long_edge) / static_cast<double>(kCanonicalLongEdge)
            : 1.0;
    payload->already_canonical = (long_edge == kCanonicalLongEdge);
    payload->canonical_pool = std::move(canonical_pool);

    ScreenshotFrame frame;
    frame.payload_ = std::move(payload);
    return frame;
}

ScreenshotFrame ScreenshotFrame::from_mat(
        const cv::Mat& image,
        std::uint64_t frame_id,
        long long timestamp_ms,
        std::shared_ptr<FramePool> canonical_pool
)
{
    if (image.empty()) {
        return ScreenshotFrame{};
    }
    auto owner = std::make_shared<const cv::Mat>(image.clone());
    return from_published(std::move(owner), frame_id, timestamp_ms, std::move(canonical_pool));
}

ScreenshotFrame ScreenshotFrame::from_unique_mat(
        cv::Mat&& image,
        std::uint64_t frame_id,
        long long timestamp_ms,
        std::shared_ptr<FramePool> canonical_pool
)
{
    if (image.empty()) {
        return ScreenshotFrame{};
    }
    cv::Mat owned = is_exclusively_owned_contiguous(image) ? std::move(image) : image.clone();
    auto owner = std::make_shared<const cv::Mat>(std::move(owned));
    return from_published(std::move(owner), frame_id, timestamp_ms, std::move(canonical_pool));
}

bool ScreenshotFrame::empty() const noexcept
{
    return !payload_ || !payload_->native_owner || payload_->native_owner->empty();
}

std::uint64_t ScreenshotFrame::frame_id() const noexcept
{
    return payload_ ? payload_->frame_id : 0;
}

long long ScreenshotFrame::timestamp_ms() const noexcept
{
    return payload_ ? payload_->timestamp_ms : 0;
}

int ScreenshotFrame::native_width() const noexcept
{
    return empty() ? 0 : payload_->native_owner->cols;
}

int ScreenshotFrame::native_height() const noexcept
{
    return empty() ? 0 : payload_->native_owner->rows;
}

double ScreenshotFrame::screen_ratio() const noexcept
{
    return payload_ ? payload_->screen_ratio : 1.0;
}

bool ScreenshotFrame::is_canonical_1280() const noexcept
{
    return payload_ && payload_->already_canonical;
}

const cv::Mat& ScreenshotFrame::native() const noexcept
{
    if (empty()) {
        return empty_mat();
    }
    return *payload_->native_owner;
}

const cv::Mat& ScreenshotFrame::canonical_1280() const
{
    if (empty()) {
        return empty_mat();
    }
    if (payload_->already_canonical) {
        return *payload_->native_owner;
    }

    std::call_once(payload_->canonical_once, [this]() {
        const cv::Mat& src = *payload_->native_owner;
        int target_w = 0;
        int target_h = 0;
        if (src.cols >= src.rows) {
            target_w = kCanonicalLongEdge;
            target_h = (std::max)(
                    1,
                    static_cast<int>(std::lround(
                            static_cast<double>(src.rows) * static_cast<double>(kCanonicalLongEdge) /
                            static_cast<double>(src.cols)
                    ))
            );
        } else {
            target_h = kCanonicalLongEdge;
            target_w = (std::max)(
                    1,
                    static_cast<int>(std::lround(
                            static_cast<double>(src.cols) * static_cast<double>(kCanonicalLongEdge) /
                            static_cast<double>(src.rows)
                    ))
            );
        }

        const int long_edge = (std::max)(src.cols, src.rows);
        const int interpolation = (long_edge > kCanonicalLongEdge) ? cv::INTER_AREA : cv::INTER_CUBIC;

        if (payload_->canonical_pool != nullptr) {
            cv::Mat dst = payload_->canonical_pool->acquire(target_h, target_w, src.type());
            cv::resize(src, dst, cv::Size(target_w, target_h), 0.0, 0.0, interpolation);
            payload_->canonical_owner = payload_->canonical_pool->publish(std::move(dst));
        } else {
            cv::Mat dst;
            cv::resize(src, dst, cv::Size(target_w, target_h), 0.0, 0.0, interpolation);
            payload_->canonical_owner = std::make_shared<const cv::Mat>(std::move(dst));
        }
    });

    return payload_->canonical_owner ? *payload_->canonical_owner : empty_mat();
}

cv::Mat ScreenshotFrame::crop_native_from_1280(const BAASRectangle& region_1280) const
{
    if (empty()) {
        throw ValueError("Cannot crop empty ScreenshotFrame.");
    }
    if (!(region_1280.ul < region_1280.lr)) {
        throw ValueError(
                "Invalid Crop Image Region " + region_1280.to_string() + " , ul should be smaller than lr"
        );
    }

    const cv::Mat& src = *payload_->native_owner;
    if (payload_->already_canonical) {
        return BAASImageUtil::crop(src, region_1280);
    }

    const double ratio = payload_->screen_ratio;
    const int x1 = std::clamp(static_cast<int>(std::lround(region_1280.ul.x * ratio)), 0, src.cols);
    const int y1 = std::clamp(static_cast<int>(std::lround(region_1280.ul.y * ratio)), 0, src.rows);
    const int x2 = std::clamp(static_cast<int>(std::lround(region_1280.lr.x * ratio)), 0, src.cols);
    const int y2 = std::clamp(static_cast<int>(std::lround(region_1280.lr.y * ratio)), 0, src.rows);
    if (x1 >= x2 || y1 >= y2) {
        throw ValueError("Scaled Crop Image Region " + region_1280.to_string() + " is empty or out of bounds");
    }
    return src(cv::Range(y1, y2), cv::Range(x1, x2));
}

cv::Mat ScreenshotFrame::crop_canonical_1280(const BAASRectangle& region_1280) const
{
    if (empty()) {
        throw ValueError("Cannot crop empty ScreenshotFrame.");
    }
    return BAASImageUtil::crop(canonical_1280(), region_1280);
}

BAAS_NAMESPACE_END
