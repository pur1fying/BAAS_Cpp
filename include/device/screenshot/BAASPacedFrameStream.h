#ifndef BAAS_CPP_DEVICE_SCREENSHOT_BAASPACEDFRAMESTREAM_H_
#define BAAS_CPP_DEVICE_SCREENSHOT_BAASPACEDFRAMESTREAM_H_

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <thread>

#include "ScreenshotFrame.h"
#include "core_defines.h"
#include "device/screenshot/BAASScreenshot.h"

BAAS_NAMESPACE_BEGIN

class BAASWaitTimer;

struct PacedFrameStreamConfig {
    // Target FPS (e.g., 10.0, 20.0, 30.0). Non-positive values capture unthrottled.
    double target_fps = 30.0;
    // Maximum frames buffered in FIFO mode before non-blocking drop.
    std::size_t queue_capacity = 32;
    // FramePool idle buffer cap; 0 automatically sizes to queue_capacity + 8.
    std::size_t native_pool_capacity = 0;
    // Sub-millisecond spin tail after coarse waitable timer wakeup (microseconds).
    std::int32_t spin_tail_us = 1500;
    // Detect byte-identical consecutive frames via O(1) pointer check + memcmp.
    bool detect_exact_duplicate = true;
    // When true, overwrite a single latest-frame slot (for real-time consumers).
    bool latest_only = false;
};

struct PacedFrame {
    std::uint64_t seq = 0;
    std::int64_t scheduled_us = 0;
    std::int64_t capture_start_us = 0;
    std::int64_t capture_done_us = 0;
    std::int32_t jitter_us = 0;
    std::uint16_t dropped_before = 0;
    bool duplicate_of_prev = false;
    ScreenshotFrame frame;
};

struct PacedStreamStats {
    std::uint64_t emitted_frames = 0;
    std::uint64_t dropped_slots = 0;
    std::uint64_t queue_overflow_drops = 0;
    std::uint64_t duplicate_frames = 0;
    bool running = false;
    std::string last_error;
};

class BAASPacedFrameStream {
public:
    explicit BAASPacedFrameStream(
            BAASScreenshot& screenshot,
            PacedFrameStreamConfig config = {}
    );

    ~BAASPacedFrameStream();

    BAASPacedFrameStream(const BAASPacedFrameStream&) = delete;
    BAASPacedFrameStream& operator=(const BAASPacedFrameStream&) = delete;

    void start();

    void stop();

    [[nodiscard]] bool is_running() const noexcept;

    [[nodiscard]] bool pop_frame(
            PacedFrame& out,
            std::chrono::milliseconds timeout = std::chrono::milliseconds(100)
    );

    [[nodiscard]] bool latest_frame(PacedFrame& out) const;

    [[nodiscard]] PacedStreamStats stats() const;

    [[nodiscard]] static bool is_exact_duplicate(
            const ScreenshotFrame& prev,
            const ScreenshotFrame& cur
    ) noexcept;

private:
    void capture_loop();

    void sleep_interruptible(
            std::chrono::steady_clock::time_point deadline,
            BAASWaitTimer& timer
    ) const;

    BAASScreenshot& screenshot_;
    PacedFrameStreamConfig config_;

    std::atomic<bool> stop_requested_{false};
    std::atomic<bool> running_{false};
    std::atomic<std::uint64_t> emitted_frames_{0};
    std::atomic<std::uint64_t> dropped_slots_{0};
    std::atomic<std::uint64_t> queue_overflow_drops_{0};
    std::atomic<std::uint64_t> duplicate_frames_{0};

    std::mutex lifecycle_mutex_;
    mutable std::mutex mutex_;
    std::condition_variable cv_;
    std::deque<PacedFrame> queue_;
    PacedFrame latest_;
    bool has_latest_ = false;
    std::string last_error_;

    std::thread worker_;
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_DEVICE_SCREENSHOT_BAASPACEDFRAMESTREAM_H_
