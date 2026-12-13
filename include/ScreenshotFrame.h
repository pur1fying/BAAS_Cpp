#ifndef BAAS_CPP_SCREENSHOTFRAME_H_
#define BAAS_CPP_SCREENSHOTFRAME_H_

#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

#include <opencv2/core/mat.hpp>

#include "BAASTypes.h"
#include "core_defines.h"

BAAS_NAMESPACE_BEGIN

class FramePool {
public:
    explicit FramePool(std::size_t max_idle_buffers = 4);

    ~FramePool() = default;

    FramePool(const FramePool&) = delete;
    FramePool& operator=(const FramePool&) = delete;

    [[nodiscard]] cv::Mat acquire(
            int rows,
            int cols,
            int type
    );

    [[nodiscard]] cv::Mat acquire_any();

    [[nodiscard]] std::shared_ptr<const cv::Mat> publish(cv::Mat&& buffer);

    [[nodiscard]] std::size_t idle_count() const;

    [[nodiscard]] std::size_t max_idle() const;

    void set_max_idle(std::size_t max_idle_buffers);

    void clear();

private:
    struct State {
        mutable std::mutex mutex;
        std::vector<cv::Mat> idle;
        std::size_t max_idle = 4;

        void recycle(cv::Mat&& mat);
    };

    std::shared_ptr<State> state_;
};

class ScreenshotFrame {
public:
    ScreenshotFrame() = default;

    [[nodiscard]] static ScreenshotFrame from_published(
            std::shared_ptr<const cv::Mat> native_owner,
            std::uint64_t frame_id = 0,
            long long timestamp_ms = 0,
            std::shared_ptr<FramePool> canonical_pool = nullptr
    );

    [[nodiscard]] static ScreenshotFrame from_mat(
            const cv::Mat& image,
            std::uint64_t frame_id = 0,
            long long timestamp_ms = 0,
            std::shared_ptr<FramePool> canonical_pool = nullptr
    );

    [[nodiscard]] static ScreenshotFrame from_unique_mat(
            cv::Mat&& image,
            std::uint64_t frame_id = 0,
            long long timestamp_ms = 0,
            std::shared_ptr<FramePool> canonical_pool = nullptr
    );

    [[nodiscard]] bool empty() const noexcept;

    [[nodiscard]] std::uint64_t frame_id() const noexcept;

    [[nodiscard]] long long timestamp_ms() const noexcept;

    [[nodiscard]] int native_width() const noexcept;

    [[nodiscard]] int native_height() const noexcept;

    [[nodiscard]] double screen_ratio() const noexcept;

    [[nodiscard]] bool is_canonical_1280() const noexcept;

    [[nodiscard]] const cv::Mat& native() const noexcept;

    [[nodiscard]] const cv::Mat& canonical_1280() const;

    [[nodiscard]] cv::Mat crop_native_from_1280(const BAASRectangle& region_1280) const;

    [[nodiscard]] cv::Mat crop_canonical_1280(const BAASRectangle& region_1280) const;

private:
    struct Payload {
        std::shared_ptr<const cv::Mat> native_owner;
        std::uint64_t frame_id = 0;
        long long timestamp_ms = 0;
        double screen_ratio = 1.0;
        bool already_canonical = false;

        std::shared_ptr<FramePool> canonical_pool;
        mutable std::once_flag canonical_once;
        mutable std::shared_ptr<const cv::Mat> canonical_owner;
    };

    std::shared_ptr<const Payload> payload_;

    static const cv::Mat& empty_mat() noexcept;
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_SCREENSHOTFRAME_H_
