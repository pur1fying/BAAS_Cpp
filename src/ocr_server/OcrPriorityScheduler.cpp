#include "ocr_server/OcrPriorityScheduler.h"

#include <algorithm>
#include <chrono>
#include <stdexcept>

BAAS_NAMESPACE_BEGIN

OcrPriorityScheduler::OcrPriorityScheduler(
        std::size_t capacity,
        std::chrono::milliseconds high_timeout
)
    : capacity_(capacity), high_timeout_(high_timeout)
{
    if (capacity < 2 || capacity > 64) {
        throw std::invalid_argument("Queue capacity must be between 2 and 64");
    }
}

bool OcrPriorityScheduler::run(bool high, const std::function<void()>& operation)
{
    const auto timeout = high ? high_timeout_ : std::chrono::milliseconds(5000);
    {
        std::unique_lock lock(mutex_);
        auto& pending = high ? high_ : normal_;
        if (stopped_ || pending.size() >= (capacity_ + (high ? 1 : 0)) / 2) {
            return false;
        }
        const auto id = ++ticket_;
        pending.push_back(id);
        const bool admitted = changed_.wait_for(lock, timeout, [&]() {
            const bool serve_high = !high_.empty() && (normal_.empty() || streak_ < 4);
            return stopped_ || (!active_ && pending.front() == id && high == serve_high);
        });
        if (!admitted || stopped_) {
            std::erase(pending, id);
            changed_.notify_all();
            return false;
        }
        pending.pop_front();
        active_ = true;
        streak_ = high ? std::min(streak_ + 1, 4) : 0;
    }
    try {
        operation();
    } catch (...) {
        finish();
        throw;
    }
    finish();
    return true;
}

void OcrPriorityScheduler::finish()
{
    std::lock_guard lock(mutex_);
    active_ = false;
    changed_.notify_all();
}

void OcrPriorityScheduler::stop()
{
    std::lock_guard lock(mutex_);
    stopped_ = true;
    changed_.notify_all();
}

OcrQueueStatus OcrPriorityScheduler::status() const
{
    std::lock_guard lock(mutex_);
    return {high_.size(), normal_.size(), active_};
}

BAAS_NAMESPACE_END
