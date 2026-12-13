#include "utils/BAASWaitTimer.h"

#include <algorithm>
#include <thread>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
#include <immintrin.h>
#elif defined(__x86_64__) || defined(__i386__)
#include <immintrin.h>
#endif

BAAS_NAMESPACE_BEGIN

namespace {

inline void cpu_relax() noexcept
{
#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
    _mm_pause();
#elif defined(__x86_64__) || defined(__i386__)
    _mm_pause();
#elif defined(__aarch64__) || defined(__arm__)
    __asm__ __volatile__("yield");
#else
    std::this_thread::yield();
#endif
}

} // namespace

struct BAASWaitTimer::Impl {
#ifdef _WIN32
    HANDLE timer = nullptr;

    Impl() noexcept
    {
#ifdef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
        timer = CreateWaitableTimerExW(
                nullptr,
                nullptr,
                CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                TIMER_ALL_ACCESS
        );
#endif
    }

    ~Impl() noexcept
    {
        if (timer != nullptr) {
            CloseHandle(timer);
            timer = nullptr;
        }
    }
#endif
};

BAASWaitTimer::BAASWaitTimer() noexcept
    : impl_(std::make_unique<Impl>())
{
}

BAASWaitTimer::~BAASWaitTimer() noexcept = default;

BAASWaitTimer::BAASWaitTimer(BAASWaitTimer&&) noexcept = default;

BAASWaitTimer& BAASWaitTimer::operator=(BAASWaitTimer&&) noexcept = default;

bool BAASWaitTimer::has_high_resolution_timer() const noexcept
{
#ifdef _WIN32
    return impl_ != nullptr && impl_->timer != nullptr;
#else
    return false;
#endif
}

void BAASWaitTimer::wait_until(
        std::chrono::steady_clock::time_point deadline,
        std::int32_t spin_tail_us
) const
{
    auto now = std::chrono::steady_clock::now();
    if (deadline <= now) {
        return;
    }

    const auto spin_duration = spin_tail_us > 0
            ? std::chrono::microseconds(spin_tail_us)
            : std::chrono::microseconds(0);
    const auto sleep_target = deadline - spin_duration;

    if (sleep_target > now) {
#ifdef _WIN32
        if (impl_ != nullptr && impl_->timer != nullptr) {
            const auto remaining_ns =
                    std::chrono::duration_cast<std::chrono::nanoseconds>(sleep_target - now).count();
            const LONGLONG ticks_100ns = (std::max)(LONGLONG(1), static_cast<LONGLONG>(remaining_ns / 100LL));
            LARGE_INTEGER due_time;
            due_time.QuadPart = -ticks_100ns;
            if (SetWaitableTimer(impl_->timer, &due_time, 0, nullptr, nullptr, FALSE)) {
                WaitForSingleObject(impl_->timer, INFINITE);
            } else {
                std::this_thread::sleep_until(sleep_target);
            }
        } else {
            std::this_thread::sleep_until(sleep_target);
        }
#else
        std::this_thread::sleep_until(sleep_target);
#endif
    }

    if (spin_duration.count() > 0) {
        while (std::chrono::steady_clock::now() < deadline) {
            cpu_relax();
        }
    }
}

BAAS_NAMESPACE_END
