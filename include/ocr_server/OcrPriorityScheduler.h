#ifndef BAAS_CPP_OCR_SERVER_OCRPRIORITYSCHEDULER_H_
#define BAAS_CPP_OCR_SERVER_OCRPRIORITYSCHEDULER_H_

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>

#include "core_defines.h"

BAAS_NAMESPACE_BEGIN

struct OcrQueueStatus {
    std::size_t high;
    std::size_t normal;
    bool active;
};

class OcrPriorityScheduler {
public:
    explicit OcrPriorityScheduler(
            std::size_t capacity,
            std::chrono::milliseconds high_timeout = std::chrono::milliseconds(500)
    );

    bool run(bool high, const std::function<void()>& operation);
    void stop();
    OcrQueueStatus status() const;

private:
    void finish();

    const std::size_t capacity_;
    const std::chrono::milliseconds high_timeout_;
    mutable std::mutex mutex_;
    std::condition_variable changed_;
    std::deque<std::uint64_t> high_;
    std::deque<std::uint64_t> normal_;
    std::uint64_t ticket_ = 0;
    int streak_ = 0;
    bool active_ = false;
    bool stopped_ = false;
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_OCR_SERVER_OCRPRIORITYSCHEDULER_H_
