#ifndef BAAS_CPP_UTILS_BAASWAITTIMER_H_
#define BAAS_CPP_UTILS_BAASWAITTIMER_H_

#include <chrono>
#include <cstdint>
#include <memory>

#include "core_defines.h"

BAAS_NAMESPACE_BEGIN

class BAASWaitTimer {
public:
    BAASWaitTimer() noexcept;

    ~BAASWaitTimer() noexcept;

    BAASWaitTimer(const BAASWaitTimer&) = delete;
    BAASWaitTimer& operator=(const BAASWaitTimer&) = delete;
    BAASWaitTimer(BAASWaitTimer&&) noexcept;
    BAASWaitTimer& operator=(BAASWaitTimer&&) noexcept;

    void wait_until(
            std::chrono::steady_clock::time_point deadline,
            std::int32_t spin_tail_us = 0
    ) const;

    [[nodiscard]] bool has_high_resolution_timer() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_UTILS_BAASWAITTIMER_H_
