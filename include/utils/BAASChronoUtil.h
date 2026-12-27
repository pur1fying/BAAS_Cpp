#ifndef BAAS_CPP_UTILS_BAASCHRONOUTIL_H_
#define BAAS_CPP_UTILS_BAASCHRONOUTIL_H_

#include <chrono>
#include <cstdint>
#include <thread>

#include "core_defines.h"

BAAS_NAMESPACE_BEGIN

class BAASChronoUtil {
public:
    // Wall-clock Unix epoch time in milliseconds (system_clock).
    [[nodiscard]] static long long getCurrentTimeMS();

    // Monotonic time in milliseconds backed by steady_clock (immune to NTP/wall-clock jumps).
    [[nodiscard]] static std::int64_t monotonic_ms() noexcept;

    // Wall-clock Unix epoch time in seconds (Y2038-safe 64-bit integer).
    [[nodiscard]] static std::int64_t epoch_sec() noexcept;

    // Compatibility alias for epoch_sec(), upgraded to int64_t for Y2038 safety.
    [[nodiscard]] static std::int64_t getCurrentTimeStamp() noexcept;

    static inline void sleepMS(int ms)
    {
        if (ms > 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(ms));
        }
    }

    static inline void sleepS(int s)
    {
        if (s > 0) {
            std::this_thread::sleep_for(std::chrono::seconds(s));
        }
    }
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_UTILS_BAASCHRONOUTIL_H_
