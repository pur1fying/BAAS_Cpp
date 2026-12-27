#include "ocr_server/OcrPriorityScheduler.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <stdexcept>

BAAS_NAMESPACE_BEGIN

namespace {

// Monotonic EEVDF weights for priority 0..10 (higher priority = shorter virtual slice).
constexpr std::uint64_t kBaseVirtualSlice = 1024000ULL;
constexpr std::uint64_t kMinDispatchStep = 250ULL;
constexpr std::array<std::uint64_t, 11> kPriorityWeights = {
    100ULL,   // pri 0
    130ULL,   // pri 1
    170ULL,   // pri 2
    220ULL,   // pri 3
    290ULL,   // pri 4
    380ULL,   // pri 5  (default normal)
    500ULL,   // pri 6
    660ULL,   // pri 7
    1024ULL,  // pri 8  (high-priority threshold)
    1576ULL,  // pri 9  (default high-priority battle lane)
    2048ULL   // pri 10 (urgent)
};

constexpr std::uint64_t virtual_slice_for(int priority) noexcept
{
    return kBaseVirtualSlice / kPriorityWeights[static_cast<std::size_t>(priority)];
}

} // namespace

OcrPriorityScheduler::OcrPriorityScheduler(
        std::size_t capacity,
        std::chrono::milliseconds high_timeout,
        std::size_t max_high_concurrent,
        std::size_t max_low_concurrent
)
    : capacity_(capacity),
      high_timeout_(high_timeout),
      max_high_concurrent_(max_high_concurrent),
      max_low_concurrent_(max_low_concurrent)
{
    if (capacity < 2 || capacity > 64) {
        throw std::invalid_argument("Queue capacity must be between 2 and 64");
    }
    if (max_high_concurrent == 0) {
        throw std::invalid_argument("High-priority concurrency must be at least 1");
    }
    pending_.reserve(capacity);
}

std::uint64_t OcrPriorityScheduler::best_overall_id_locked() const noexcept
{
    const PendingEntry* best = nullptr;
    for (const auto& entry : pending_) {
        if (best == nullptr ||
            entry.vd < best->vd ||
            (entry.vd == best->vd && entry.id < best->id)) {
            best = &entry;
        }
    }
    return best != nullptr ? best->id : 0;
}

std::uint64_t OcrPriorityScheduler::best_high_id_locked() const noexcept
{
    const PendingEntry* best = nullptr;
    for (const auto& entry : pending_) {
        if (!entry.high) {
            continue;
        }
        if (best == nullptr ||
            entry.vd < best->vd ||
            (entry.vd == best->vd && entry.id < best->id)) {
            best = &entry;
        }
    }
    return best != nullptr ? best->id : 0;
}

bool OcrPriorityScheduler::can_admit_locked(
        std::uint64_t id,
        bool& use_high_lane
) const noexcept
{
    const PendingEntry* self = nullptr;
    for (const auto& entry : pending_) {
        if (entry.id == id) {
            self = &entry;
            break;
        }
    }
    if (self == nullptr) {
        return false;
    }

    if (max_low_concurrent_ == 0) {
        // Single-pool fair priority mode (max_high_concurrent_ total slots shared by all priorities).
        if (active_high_ < max_high_concurrent_ && id == best_overall_id_locked()) {
            use_high_lane = true;
            return true;
        }
        return false;
    }

    // Dedicated high-priority lane (reserved exclusively for pri >= kHighPriorityThreshold).
    if (self->high && active_high_ < max_high_concurrent_ && id == best_high_id_locked()) {
        use_high_lane = true;
        return true;
    }

    // Low/shared lane: highest-urgency (smallest virtual deadline) request across all priorities.
    if (active_low_ < max_low_concurrent_ && id == best_overall_id_locked()) {
        use_high_lane = false;
        return true;
    }

    return false;
}

bool OcrPriorityScheduler::has_free_slot_locked() const noexcept
{
    if (max_low_concurrent_ == 0) {
        return active_high_ < max_high_concurrent_;
    }
    return active_low_ < max_low_concurrent_ ||
           (active_high_ < max_high_concurrent_ && pending_high_count_ > 0);
}

bool OcrPriorityScheduler::run_with_priority(
        int priority,
        const std::function<void()>& operation
)
{
    const int pri = clamp_priority(priority);
    const bool high = is_high_priority(pri);
    const auto timeout = high ? high_timeout_ : std::chrono::milliseconds(5000);
    bool used_high_lane = false;

    {
        std::unique_lock<std::mutex> lock(mutex_);
        const std::size_t lane_limit = high ? (capacity_ + 1) / 2 : capacity_ / 2;
        const std::size_t lane_count = high ? pending_high_count_ : pending_low_count_;
        if (stopped_ || lane_count >= lane_limit) {
            return false;
        }

        const std::uint64_t id = ++ticket_;
        const std::size_t pri_idx = static_cast<std::size_t>(pri);
        const std::uint64_t vslice = virtual_slice_for(pri);
        const std::uint64_t ve = (std::max)(vclock_, class_vruntime_[pri_idx]);
        const std::uint64_t vd = ve + vslice;
        class_vruntime_[pri_idx] = vd;

        pending_.push_back(PendingEntry{id, pri, high, ve, vd});
        if (high) {
            ++pending_high_count_;
        } else {
            ++pending_low_count_;
        }

        const bool admitted = changed_.wait_for(lock, timeout, [&]() {
            return stopped_ || can_admit_locked(id, used_high_lane);
        });

        auto it = std::find_if(pending_.begin(), pending_.end(), [id](const PendingEntry& entry) {
            return entry.id == id;
        });

        if (!admitted || stopped_ || it == pending_.end()) {
            if (it != pending_.end()) {
                pending_.erase(it);
                if (high) {
                    --pending_high_count_;
                } else {
                    --pending_low_count_;
                }
                const bool has_same_pri = std::any_of(
                        pending_.begin(),
                        pending_.end(),
                        [pri](const PendingEntry& entry) { return entry.priority == pri; }
                );
                if (!has_same_pri) {
                    class_vruntime_[pri_idx] = vclock_;
                }
            }
            changed_.notify_all();
            return false;
        }

        const PendingEntry selected = *it;
        pending_.erase(it);
        if (high) {
            --pending_high_count_;
        } else {
            --pending_low_count_;
        }

        if (used_high_lane) {
            ++active_high_;
        } else {
            ++active_low_;
        }

        if (pending_.empty()) {
            vclock_ = (std::max)(vclock_, selected.vd);
        } else {
            vclock_ = (std::max)(vclock_ + kMinDispatchStep, selected.ve);
        }

        if (!pending_.empty() && has_free_slot_locked()) {
            changed_.notify_all();
        }
    }

    try {
        operation();
    } catch (...) {
        finish(used_high_lane);
        throw;
    }
    finish(used_high_lane);
    return true;
}

bool OcrPriorityScheduler::run(
        bool high,
        const std::function<void()>& operation
)
{
    return run_with_priority(high ? kDefaultHighPriority : kDefaultPriority, operation);
}

void OcrPriorityScheduler::finish(bool used_high_lane)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (used_high_lane) {
        if (active_high_ > 0) {
            --active_high_;
        }
    } else {
        if (active_low_ > 0) {
            --active_low_;
        }
    }
    if (pending_.empty() && active_high_ == 0 && active_low_ == 0) {
        for (const auto vr : class_vruntime_) {
            if (vr > vclock_) {
                vclock_ = vr;
            }
        }
        class_vruntime_.fill(vclock_);
    }
    changed_.notify_all();
}

void OcrPriorityScheduler::stop()
{
    std::lock_guard<std::mutex> lock(mutex_);
    stopped_ = true;
    changed_.notify_all();
}

OcrQueueStatus OcrPriorityScheduler::status() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    const std::size_t active_total = active_high_ + active_low_;
    return OcrQueueStatus{
        pending_high_count_,
        pending_low_count_,
        active_total > 0,
        active_total,
        active_high_,
        active_low_
    };
}

BAAS_NAMESPACE_END
