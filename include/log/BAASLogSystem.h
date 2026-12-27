#ifndef BAAS_CPP_LOG_BAASLOGSYSTEM_H_
#define BAAS_CPP_LOG_BAASLOGSYSTEM_H_

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string_view>

#include "core_defines.h"
#include "log/BAASLogTypes.h"
#include "log/BAASModuleLogger.h"

BAAS_NAMESPACE_BEGIN

class BAASLogSystem {
public:
    static void init(const BAASLogConfig& config);

    static void shutdown() noexcept;

    [[nodiscard]] static bool is_initialized() noexcept;

    static void set_level_filter(
            std::string_view target_prefix,
            BAASLogLevel level
    );

    static void clear_level_filters();

    static void flush() noexcept;

    [[nodiscard]] static bool emergency_flush_to(const std::filesystem::path& output_path) noexcept;

    [[nodiscard]] static std::filesystem::path current_log_file();

    [[nodiscard]] static std::uint64_t stderr_dropped_count() noexcept;

    [[nodiscard]] static std::size_t queue_overrun_count() noexcept;

    static std::size_t sweep_retention(
            const std::filesystem::path& log_dir,
            const BAASLogRetentionConfig& retention,
            const BAASLogClockFn& clock_fn = {},
            const std::filesystem::path& active_file = {}
    ) noexcept;
};

class BAASLogSystemGuard {
public:
    explicit BAASLogSystemGuard(const BAASLogConfig& config)
    {
        BAASLogSystem::init(config);
    }

    ~BAASLogSystemGuard() noexcept
    {
        BAASLogSystem::shutdown();
    }

    BAASLogSystemGuard(const BAASLogSystemGuard&) = delete;
    BAASLogSystemGuard& operator=(const BAASLogSystemGuard&) = delete;
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_LOG_BAASLOGSYSTEM_H_
