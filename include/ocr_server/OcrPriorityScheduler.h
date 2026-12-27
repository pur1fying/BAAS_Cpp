#ifndef BAAS_CPP_OCR_SERVER_OCRPRIORITYSCHEDULER_H_
#define BAAS_CPP_OCR_SERVER_OCRPRIORITYSCHEDULER_H_

#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <vector>

#include "core_defines.h"

BAAS_NAMESPACE_BEGIN

struct OcrQueueStatus {
    std::size_t high = 0;
    std::size_t normal = 0;
    bool active = false;
    std::size_t active_count = 0;
    std::size_t active_high = 0;
    std::size_t active_low = 0;
};

class OcrPriorityScheduler {
public:
    static constexpr int kMinPriority = 0;
    static constexpr int kDefaultPriority = 5;
    static constexpr int kHighPriorityThreshold = 8;
    static constexpr int kDefaultHighPriority = 9;
    static constexpr int kMaxPriority = 10;

    [[nodiscard]] static constexpr int clamp_priority(int priority) noexcept
    {
        return priority < kMinPriority
                ? kMinPriority
                : (priority > kMaxPriority ? kMaxPriority : priority);
    }

    [[nodiscard]] static constexpr bool is_high_priority(int priority) noexcept
    {
        return clamp_priority(priority) >= kHighPriorityThreshold;
    }

    explicit OcrPriorityScheduler(
            std::size_t capacity,
            std::chrono::milliseconds high_timeout = std::chrono::milliseconds(500),
            std::size_t max_high_concurrent = 1,
            std::size_t max_low_concurrent = 0
    );

    bool run_with_priority(
            int priority,
            const std::function<void()>& operation
    );

    bool run(
            bool high,
            const std::function<void()>& operation
    );

    void stop();

    [[nodiscard]] OcrQueueStatus status() const;

private:
    struct PendingEntry {
        std::uint64_t id = 0;
        int priority = kDefaultPriority;
        bool high = false;
        std::uint64_t ve = 0;
        std::uint64_t vd = 0;
    };

    [[nodiscard]] std::uint64_t best_overall_id_locked() const noexcept;
    [[nodiscard]] std::uint64_t best_high_id_locked() const noexcept;
    [[nodiscard]] bool can_admit_locked(
            std::uint64_t id,
            bool& use_high_lane
    ) const noexcept;
    [[nodiscard]] bool has_free_slot_locked() const noexcept;
    void finish(bool used_high_lane);

    const std::size_t capacity_;
    const std::chrono::milliseconds high_timeout_;
    const std::size_t max_high_concurrent_;
    const std::size_t max_low_concurrent_;
    mutable std::mutex mutex_;
    std::condition_variable changed_;
    std::vector<PendingEntry> pending_;
    std::array<std::uint64_t, 11> class_vruntime_{};
    std::uint64_t vclock_ = 0;
    std::uint64_t ticket_ = 0;
    std::size_t pending_high_count_ = 0;
    std::size_t pending_low_count_ = 0;
    std::size_t active_high_ = 0;
    std::size_t active_low_ = 0;
    bool stopped_ = false;
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_OCR_SERVER_OCRPRIORITYSCHEDULER_H_
