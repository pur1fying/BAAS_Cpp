#include "utils/BAASChronoUtil.h"

#include <chrono>

BAAS_NAMESPACE_BEGIN

long long BAASChronoUtil::getCurrentTimeMS()
{
    const auto now = std::chrono::system_clock::now();
    const auto duration = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch());
    return static_cast<long long>(duration.count());
}

std::int64_t BAASChronoUtil::monotonic_ms() noexcept
{
    const auto now = std::chrono::steady_clock::now();
    const auto duration = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch());
    return static_cast<std::int64_t>(duration.count());
}

std::int64_t BAASChronoUtil::epoch_sec() noexcept
{
    const auto now = std::chrono::system_clock::now();
    const auto duration = std::chrono::duration_cast<std::chrono::seconds>(now.time_since_epoch());
    return static_cast<std::int64_t>(duration.count());
}

std::int64_t BAASChronoUtil::getCurrentTimeStamp() noexcept
{
    return epoch_sec();
}

BAAS_NAMESPACE_END
