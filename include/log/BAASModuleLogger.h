#ifndef BAAS_CPP_LOG_BAASMODULELOGGER_H_
#define BAAS_CPP_LOG_BAASMODULELOGGER_H_

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>

#include "core_defines.h"
#include "log/BAASLogTypes.h"
#include "utils/BAASTextUtil.h"

BAAS_NAMESPACE_BEGIN

struct BAASLogTargetNode {
    std::atomic<std::uint8_t> level{static_cast<std::uint8_t>(BAASLogLevel::OFF)};
    std::string target;
};

struct BAASLogBoundContext;

struct BAASLogThrottleState {
    alignas(64) std::atomic<std::int64_t> last_emit_ms{(std::numeric_limits<std::int64_t>::min)()};
    alignas(64) std::atomic<std::uint64_t> suppressed{0};

    [[nodiscard]] bool try_acquire(
            std::int64_t interval_ms,
            std::uint64_t& suppressed_out
    ) noexcept;
};

struct BAASLogEmptyStorage {};

template <typename T>
using BAASLogArgStorage = std::conditional_t<
        std::is_same_v<std::remove_cvref_t<T>, std::filesystem::path>,
        std::string,
        BAASLogEmptyStorage>;

[[nodiscard]] inline std::string_view baas_as_log_key(std::string_view key) noexcept
{
    return key;
}

[[nodiscard]] inline std::string_view baas_as_log_key(const std::string& key) noexcept
{
    return key;
}

[[nodiscard]] inline std::string_view baas_as_log_key(const char* key) noexcept
{
    return key != nullptr ? std::string_view(key) : std::string_view{};
}

[[nodiscard]] inline BAASLogFieldView baas_make_field_view(
        std::string_view key,
        std::string_view val
) noexcept
{
    BAASLogFieldView out{};
    out.key = key;
    out.str_val = val;
    out.kind = BAASLogFieldKind::STRING;
    return out;
}

[[nodiscard]] inline BAASLogFieldView baas_make_field_view(
        std::string_view key,
        const std::string& val
) noexcept
{
    return baas_make_field_view(key, std::string_view(val));
}

[[nodiscard]] inline BAASLogFieldView baas_make_field_view(
        std::string_view key,
        const char* val
) noexcept
{
    return baas_make_field_view(key, val != nullptr ? std::string_view(val) : std::string_view("(null)"));
}

template <typename T, std::enable_if_t<std::is_same_v<T, bool>, int> = 0>
[[nodiscard]] inline BAASLogFieldView baas_make_field_view(std::string_view key, T val) noexcept
{
    BAASLogFieldView out{};
    out.key = key;
    out.bool_val = val;
    out.kind = BAASLogFieldKind::BOOL;
    return out;
}

template <typename T, std::enable_if_t<std::is_integral_v<T> && std::is_signed_v<T>, int> = 0>
[[nodiscard]] inline BAASLogFieldView baas_make_field_view(std::string_view key, T val) noexcept
{
    BAASLogFieldView out{};
    out.key = key;
    out.i64_val = static_cast<std::int64_t>(val);
    out.kind = BAASLogFieldKind::INT64;
    return out;
}

template <
        typename T,
        std::enable_if_t<std::is_integral_v<T> && std::is_unsigned_v<T> && !std::is_same_v<T, bool>, int> = 0>
[[nodiscard]] inline BAASLogFieldView baas_make_field_view(std::string_view key, T val) noexcept
{
    BAASLogFieldView out{};
    out.key = key;
    out.u64_val = static_cast<std::uint64_t>(val);
    out.kind = BAASLogFieldKind::UINT64;
    return out;
}

template <typename T, std::enable_if_t<std::is_floating_point_v<T>, int> = 0>
[[nodiscard]] inline BAASLogFieldView baas_make_field_view(std::string_view key, T val) noexcept
{
    BAASLogFieldView out{};
    out.key = key;
    out.dbl_val = static_cast<double>(val);
    out.kind = BAASLogFieldKind::DOUBLE;
    return out;
}

template <typename T>
[[nodiscard]] inline BAASLogFieldView baas_bind_field_view(
        std::string_view key,
        const T& val,
        BAASLogEmptyStorage&
) noexcept
{
    return baas_make_field_view(key, val);
}

[[nodiscard]] inline BAASLogFieldView baas_bind_field_view(
        std::string_view key,
        const std::filesystem::path& val,
        std::string& storage
)
{
    storage = BAASTextUtil::path_to_utf8(val);
    return baas_make_field_view(key, std::string_view(storage));
}

class BAASModuleLogger {
public:
    BAASModuleLogger() noexcept = default;

    [[nodiscard]] inline bool should_log(BAASLogLevel level) const noexcept
    {
        return level != BAASLogLevel::OFF &&
               node_ != nullptr &&
               static_cast<std::uint8_t>(level) >= node_->level.load(std::memory_order_relaxed);
    }

    template <typename... Args>
    inline void log(BAASLogLevel level, std::string_view event, const Args&... args) const
    {
        static_assert(sizeof...(Args) % 2 == 0, "BAAS_LOG_* requires key-value pairs");
        invoke_with_fields(
                [&](std::span<const BAASLogFieldView> f) { emit_raw(level, event, f); },
                std::forward_as_tuple(args...),
                std::make_index_sequence<sizeof...(Args) / 2>{}
        );
    }

    template <typename... Args>
    inline void log_throttled(
            BAASLogLevel level, std::uint64_t suppressed, std::string_view event, const Args&... args
    ) const
    {
        if (suppressed == 0) {
            log(level, event, args...);
        } else {
            log(level, event, args..., "suppressed", suppressed);
        }
    }

    template <typename... Args>
    [[nodiscard]] inline BAASModuleLogger with(const Args&... args) const
    {
        static_assert(sizeof...(Args) % 2 == 0, "BAASModuleLogger::with() requires key-value pairs");
        return invoke_with_fields(
                [&](std::span<const BAASLogFieldView> f) { return with_raw(f); },
                std::forward_as_tuple(args...),
                std::make_index_sequence<sizeof...(Args) / 2>{}
        );
    }

private:
    friend BAASModuleLogger baas_get_logger(std::string_view target);

    BAASModuleLogger(
            std::shared_ptr<const BAASLogTargetNode> node,
            std::shared_ptr<const BAASLogBoundContext> bound
    ) noexcept;

    void emit_raw(
            BAASLogLevel level,
            std::string_view event,
            std::span<const BAASLogFieldView> fields
    ) const noexcept;

    [[nodiscard]] BAASModuleLogger with_raw(
            std::span<const BAASLogFieldView> fields
    ) const;

    template <typename Fn, std::size_t... Is, typename Tuple>
    static inline auto invoke_with_fields(Fn&& fn, const Tuple& args, std::index_sequence<Is...>)
    {
        if constexpr (sizeof...(Is) == 0) {
            return fn(std::span<const BAASLogFieldView>{});
        } else {
            std::tuple<BAASLogArgStorage<std::tuple_element_t<2 * Is + 1, Tuple>>...> storage;
            std::array<BAASLogFieldView, sizeof...(Is)> views{baas_bind_field_view(
                    baas_as_log_key(std::get<2 * Is>(args)), std::get<2 * Is + 1>(args), std::get<Is>(storage)
            )...};
            return fn(std::span<const BAASLogFieldView>(views));
        }
    }

    std::shared_ptr<const BAASLogTargetNode> node_;
    std::shared_ptr<const BAASLogBoundContext> bound_;
};

[[nodiscard]] BAASModuleLogger baas_get_logger(std::string_view target);

BAAS_NAMESPACE_END

#define BAAS_LOG_LEVEL_TRACE ::baas::BAASLogLevel::TRACE
#define BAAS_LOG_LEVEL_DEBUG ::baas::BAASLogLevel::DEBUG
#define BAAS_LOG_LEVEL_INFO ::baas::BAASLogLevel::INFO
#define BAAS_LOG_LEVEL_WARN ::baas::BAASLogLevel::WARN
#define BAAS_LOG_LEVEL_ERROR ::baas::BAASLogLevel::ERR
#define BAAS_LOG_LEVEL_ERR ::baas::BAASLogLevel::ERR
#define BAAS_LOG_LEVEL_CRIT ::baas::BAASLogLevel::CRIT

#define BAAS_LOG_AT(logger, level, ...)                                                   \
    do {                                                                                  \
        const auto& baas_log_ref_ = (logger);                                             \
        if (baas_log_ref_.should_log((level))) {                                          \
            baas_log_ref_.log((level), __VA_ARGS__);                                      \
        }                                                                                 \
    } while (false)

#define BAAS_LOG_THROTTLED(logger, interval_ms, level_token, ...)                         \
    do {                                                                                  \
        const auto& baas_log_ref_ = (logger);                                             \
        constexpr ::baas::BAASLogLevel baas_log_lvl_ = BAAS_LOG_LEVEL_##level_token;      \
        if (baas_log_ref_.should_log(baas_log_lvl_)) {                                    \
            static ::baas::BAASLogThrottleState baas_log_throttle_;                       \
            std::uint64_t baas_log_suppressed_ = 0;                                       \
            if (baas_log_throttle_.try_acquire((interval_ms), baas_log_suppressed_)) {    \
                baas_log_ref_.log_throttled(                                              \
                        baas_log_lvl_,                                                    \
                        baas_log_suppressed_,                                             \
                        __VA_ARGS__                                                       \
                );                                                                        \
            }                                                                             \
        }                                                                                 \
    } while (false)

#define BAAS_LOG_TRACE(logger, ...) BAAS_LOG_AT((logger), ::baas::BAASLogLevel::TRACE, __VA_ARGS__)
#define BAAS_LOG_DEBUG(logger, ...) BAAS_LOG_AT((logger), ::baas::BAASLogLevel::DEBUG, __VA_ARGS__)
#define BAAS_LOG_INFO(logger, ...) BAAS_LOG_AT((logger), ::baas::BAASLogLevel::INFO, __VA_ARGS__)
#define BAAS_LOG_WARN(logger, ...) BAAS_LOG_AT((logger), ::baas::BAASLogLevel::WARN, __VA_ARGS__)
#define BAAS_LOG_ERROR(logger, ...) BAAS_LOG_AT((logger), ::baas::BAASLogLevel::ERR, __VA_ARGS__)
#define BAAS_LOG_CRIT(logger, ...) BAAS_LOG_AT((logger), ::baas::BAASLogLevel::CRIT, __VA_ARGS__)

#endif // BAAS_CPP_LOG_BAASMODULELOGGER_H_
