#include "device/screenshot/BAASPacedFrameStream.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <exception>
#include <limits>
#include <utility>

#include "utils/BAASWaitTimer.h"

BAAS_NAMESPACE_BEGIN

namespace {

constexpr auto kInterruptSlice = std::chrono::milliseconds(50);

[[nodiscard]] std::int64_t to_microseconds(std::chrono::steady_clock::duration d) noexcept
{
    return std::chrono::duration_cast<std::chrono::microseconds>(d).count();
}

} // namespace

BAASPacedFrameStream::BAASPacedFrameStream(
        BAASScreenshot& screenshot,
        PacedFrameStreamConfig config
)
    : screenshot_(screenshot),
      config_(config)
{
    if (config_.queue_capacity == 0) {
        config_.queue_capacity = 1;
    }
}

BAASPacedFrameStream::~BAASPacedFrameStream()
{
    stop();
}

void BAASPacedFrameStream::start()
{
    std::lock_guard<std::mutex> lifecycle_lock(lifecycle_mutex_);
    if (running_.load(std::memory_order_acquire)) {
        return;
    }
    if (worker_.joinable()) {
        worker_.join();
    }

    const std::size_t desired_pool = config_.native_pool_capacity > 0
            ? config_.native_pool_capacity
            : (config_.latest_only ? 4u : config_.queue_capacity + 8u);
    screenshot_.set_native_pool_capacity(desired_pool);

    {
        std::lock_guard<std::mutex> lock(mutex_);
        queue_.clear();
        latest_ = PacedFrame{};
        has_latest_ = false;
        last_error_.clear();
        emitted_frames_.store(0, std::memory_order_relaxed);
        dropped_slots_.store(0, std::memory_order_relaxed);
        queue_overflow_drops_.store(0, std::memory_order_relaxed);
        duplicate_frames_.store(0, std::memory_order_relaxed);
        stop_requested_.store(false, std::memory_order_release);
        running_.store(true, std::memory_order_release);
    }

    try {
        worker_ = std::thread(&BAASPacedFrameStream::capture_loop, this);
    } catch (...) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stop_requested_.store(true, std::memory_order_release);
            running_.store(false, std::memory_order_release);
        }
        cv_.notify_all();
        throw;
    }
}

void BAASPacedFrameStream::stop()
{
    std::lock_guard<std::mutex> lifecycle_lock(lifecycle_mutex_);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stop_requested_.store(true, std::memory_order_release);
    }
    cv_.notify_all();
    if (worker_.joinable()) {
        worker_.join();
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        running_.store(false, std::memory_order_release);
    }
    cv_.notify_all();
}

bool BAASPacedFrameStream::is_running() const noexcept
{
    return running_.load(std::memory_order_acquire);
}

bool BAASPacedFrameStream::pop_frame(
        PacedFrame& out,
        std::chrono::milliseconds timeout
)
{
    std::unique_lock<std::mutex> lock(mutex_);
    const bool ready = cv_.wait_for(
            lock,
            timeout,
            [this]() {
                return !queue_.empty() ||
                       !running_.load(std::memory_order_acquire) ||
                       stop_requested_.load(std::memory_order_acquire);
            }
    );
    if (!ready || queue_.empty()) {
        return false;
    }
    out = std::move(queue_.front());
    queue_.pop_front();
    return true;
}

bool BAASPacedFrameStream::latest_frame(PacedFrame& out) const
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (!has_latest_) {
        return false;
    }
    out = latest_;
    return true;
}

PacedStreamStats BAASPacedFrameStream::stats() const
{
    PacedStreamStats snapshot;
    snapshot.emitted_frames = emitted_frames_.load(std::memory_order_relaxed);
    snapshot.dropped_slots = dropped_slots_.load(std::memory_order_relaxed);
    snapshot.queue_overflow_drops = queue_overflow_drops_.load(std::memory_order_relaxed);
    snapshot.duplicate_frames = duplicate_frames_.load(std::memory_order_relaxed);
    snapshot.running = running_.load(std::memory_order_acquire);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        snapshot.last_error = last_error_;
    }
    return snapshot;
}

bool BAASPacedFrameStream::is_exact_duplicate(
        const ScreenshotFrame& prev,
        const ScreenshotFrame& cur
) noexcept
{
    if (prev.empty() || cur.empty()) {
        return false;
    }
    const cv::Mat& a = prev.native();
    const cv::Mat& b = cur.native();
    if (a.rows != b.rows || a.cols != b.cols || a.type() != b.type()) {
        return false;
    }
    // O(1) instant hit when backend (e.g. Scrcpy) republishes the unchanged frame owner.
    if (a.data == b.data) {
        return true;
    }
    if (!a.isContinuous() || !b.isContinuous()) {
        return false;
    }
    const std::size_t byte_count = a.total() * a.elemSize();
    return std::memcmp(a.data, b.data, byte_count) == 0;
}

void BAASPacedFrameStream::sleep_interruptible(
        std::chrono::steady_clock::time_point deadline,
        BAASWaitTimer& timer
) const
{
    while (!stop_requested_.load(std::memory_order_acquire)) {
        const auto now = std::chrono::steady_clock::now();
        if (deadline <= now) {
            return;
        }
        const auto remaining = deadline - now;
        if (remaining <= kInterruptSlice) {
            timer.wait_until(deadline, config_.spin_tail_us);
            return;
        }
        timer.wait_until(now + kInterruptSlice, 0);
    }
}

void BAASPacedFrameStream::capture_loop()
{
    constexpr double kMinPeriodNs = 1.0;
    constexpr double kMaxPeriodNs = 3600.0 * 1e9;
    constexpr std::int64_t kMinPeriodNsInt = 1LL;
    constexpr std::int64_t kMaxPeriodNsInt = 3600LL * 1000000000LL;

    BAASWaitTimer timer;
    const bool paced = std::isfinite(config_.target_fps) && config_.target_fps > 0.0;
    std::chrono::nanoseconds period_ns(0);
    if (paced) {
        const double raw_period_ns = 1e9 / config_.target_fps;
        if (!std::isfinite(raw_period_ns) || raw_period_ns >= kMaxPeriodNs) {
            period_ns = std::chrono::nanoseconds(kMaxPeriodNsInt);
        } else if (raw_period_ns <= kMinPeriodNs) {
            period_ns = std::chrono::nanoseconds(kMinPeriodNsInt);
        } else {
            const auto rounded = static_cast<std::int64_t>(std::llround(raw_period_ns));
            period_ns = std::chrono::nanoseconds(
                    std::clamp<std::int64_t>(rounded, kMinPeriodNsInt, kMaxPeriodNsInt)
            );
        }
    }

    const auto t0 = std::chrono::steady_clock::now();
    std::uint64_t slot = 0;
    std::uint64_t seq = 0;
    std::uint16_t pending_dropped = 0;
    ScreenshotFrame prev_frame;

    try {
        while (!stop_requested_.load(std::memory_order_acquire)) {
            std::chrono::steady_clock::time_point deadline;
            if (paced) {
                const std::int64_t max_ns = (std::numeric_limits<std::int64_t>::max)() / 2;
                const std::int64_t step = period_ns.count();
                const std::uint64_t max_slots =
                        (step > 0) ? static_cast<std::uint64_t>(max_ns / step) : 0ULL;
                const std::int64_t offset_ns = (slot <= max_slots)
                        ? (step * static_cast<std::int64_t>(slot))
                        : max_ns;
                deadline = t0 + std::chrono::nanoseconds(offset_ns);
            } else {
                deadline = std::chrono::steady_clock::now();
            }

            if (paced && slot > 0) {
                sleep_interruptible(deadline, timer);
                if (stop_requested_.load(std::memory_order_acquire)) {
                    break;
                }
            }

            const auto cap_start = std::chrono::steady_clock::now();
            ScreenshotFrame captured = screenshot_.immediate_capture();
            const auto cap_done = std::chrono::steady_clock::now();

            if (stop_requested_.load(std::memory_order_acquire)) {
                break;
            }

            if (captured.empty()) {
                if (paced) {
                    const auto elapsed_slots = cap_done > t0
                            ? static_cast<std::uint64_t>((cap_done - t0) / period_ns)
                            : 0ULL;
                    const std::uint64_t next_slot = (std::max)(slot + 1ULL, elapsed_slots + 1ULL);
                    const std::uint64_t skipped = next_slot - slot;
                    dropped_slots_.fetch_add(skipped, std::memory_order_relaxed);
                    const std::uint64_t clamped = (std::min)(
                            static_cast<std::uint64_t>(pending_dropped) + skipped,
                            static_cast<std::uint64_t>((std::numeric_limits<std::uint16_t>::max)())
                    );
                    pending_dropped = static_cast<std::uint16_t>(clamped);
                    slot = next_slot;
                }
                continue;
            }

            const bool is_dup = config_.detect_exact_duplicate && is_exact_duplicate(prev_frame, captured);
            if (is_dup) {
                duplicate_frames_.fetch_add(1, std::memory_order_relaxed);
            } else {
                prev_frame = captured;
            }

            const std::int64_t scheduled_us = paced ? to_microseconds(deadline - t0) : to_microseconds(cap_start - t0);
            const std::int64_t cap_start_us = to_microseconds(cap_start - t0);
            const std::int64_t cap_done_us = to_microseconds(cap_done - t0);
            const std::int64_t jitter_raw = cap_start_us - scheduled_us;
            const auto jitter_us = static_cast<std::int32_t>(std::clamp<std::int64_t>(
                    jitter_raw,
                    (std::numeric_limits<std::int32_t>::min)(),
                    (std::numeric_limits<std::int32_t>::max)()
            ));

            PacedFrame item;
            item.seq = seq++;
            item.scheduled_us = scheduled_us;
            item.capture_start_us = cap_start_us;
            item.capture_done_us = cap_done_us;
            item.jitter_us = jitter_us;
            item.dropped_before = pending_dropped;
            item.duplicate_of_prev = is_dup;
            item.frame = std::move(captured);
            pending_dropped = 0;

            emitted_frames_.fetch_add(1, std::memory_order_relaxed);

            {
                std::lock_guard<std::mutex> lock(mutex_);
                latest_ = item;
                has_latest_ = true;
                if (!config_.latest_only) {
                    if (queue_.size() >= config_.queue_capacity) {
                        queue_overflow_drops_.fetch_add(1, std::memory_order_relaxed);
                    } else {
                        queue_.push_back(std::move(item));
                    }
                }
            }
            cv_.notify_one();

            if (paced) {
                // Skip-to-Next-Slot overrun policy: never burst-catch-up behind missed deadlines.
                const auto elapsed_slots = cap_done > t0
                        ? static_cast<std::uint64_t>((cap_done - t0) / period_ns)
                        : 0ULL;
                const std::uint64_t next_slot = (std::max)(slot + 1ULL, elapsed_slots + 1ULL);
                const std::uint64_t skipped = next_slot - (slot + 1ULL);
                if (skipped > 0) {
                    dropped_slots_.fetch_add(skipped, std::memory_order_relaxed);
                    const std::uint64_t clamped = (std::min)(
                            skipped,
                            static_cast<std::uint64_t>((std::numeric_limits<std::uint16_t>::max)())
                    );
                    pending_dropped = static_cast<std::uint16_t>(clamped);
                }
                slot = next_slot;
            }
        }
    } catch (const std::exception& ex) {
        std::lock_guard<std::mutex> lock(mutex_);
        last_error_ = ex.what();
    } catch (...) {
        std::lock_guard<std::mutex> lock(mutex_);
        last_error_ = "Unknown exception in BAASPacedFrameStream capture loop.";
    }

    {
        std::lock_guard<std::mutex> lock(mutex_);
        running_.store(false, std::memory_order_release);
    }
    cv_.notify_all();
}

BAAS_NAMESPACE_END
