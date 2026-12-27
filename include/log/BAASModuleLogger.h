#ifndef BAAS_CPP_LOG_BAASMODULELOGGER_H_
#define BAAS_CPP_LOG_BAASMODULELOGGER_H_

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>

#include "core_defines.h"
#include "log/BAASLogTypes.h"
#include "utils/BAASTextUtil.h"

BAAS_NAMESPACE_BEGIN

struct BAASLogTargetNode;
struct BAASLogBoundContext;

struct BAASLogThrottleState {
    std::atomic<std::int64_t> last_emit_ms{std::numeric_limits<std::int64_t>::min()};
    std::atomic<std::uint64_t> suppressed{0};

    [[nodiscard]] bool try_acquire(
            std::int64_t interval_ms,
            std::uint64_t& suppressed_out
    ) noexcept;
};

struct BAASLogArgValue {
    BAASLogFieldKind kind = BAASLogFieldKind::STRING;
    std::string_view view;
    std::string owned;
    bool use_owned = false;
    std::int64_t i64 = 0;
    std::uint64_t u64 = 0;
    double dbl = 0.0;
    bool flag = false;

    [[nodiscard]] inline BAASLogFieldView to_view(std::string_view key) const noexcept
    {
        return BAASLogFieldView{
                key,
                kind,
                use_owned ? std::string_view(owned) : view,
                i64,
                u64,
                dbl,
                flag
        };
    }
};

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

[[nodiscard]] inline BAASLogArgValue baas_make_log_value(std::string_view val) noexcept
{
    BAASLogArgValue out;
    out.kind = BAASLogFieldKind::STRING;
    out.view = val;
    return out;
}

[[nodiscard]] inline BAASLogArgValue baas_make_log_value(const std::string& val) noexcept
{
    return baas_make_log_value(std::string_view(val));
}

[[nodiscard]] inline BAASLogArgValue baas_make_log_value(const char* val) noexcept
{
    return baas_make_log_value(val != nullptr ? std::string_view(val) : std::string_view("(null)"));
}

[[nodiscard]] inline BAASLogArgValue baas_make_log_value(const std::filesystem::path& val)
{
    BAASLogArgValue out;
    out.kind = BAASLogFieldKind::STRING;
    out.owned = BAASTextUtil::path_to_utf8(val);
    out.use_owned = true;
    return out;
}

[[nodiscard]] inline BAASLogArgValue baas_make_log_value(bool val) noexcept
{
    BAASLogArgValue out;
    out.kind = BAASLogFieldKind::BOOL;
    out.flag = val;
    return out;
}

template <
        typename T,
        std::enable_if_t<std::is_integral_v<T> && !std::is_same_v<T, bool>, int> = 0>
[[nodiscard]] inline BAASLogArgValue baas_make_log_value(T val) noexcept
{
    BAASLogArgValue out;
    if constexpr (std::is_signed_v<T>) {
        out.kind = BAASLogFieldKind::INT64;
        out.i64 = static_cast<std::int64_t>(val);
    } else {
        out.kind = BAASLogFieldKind::UINT64;
        out.u64 = static_cast<std::uint64_t>(val);
    }
    return out;
}

template <
        typename T,
        std::enable_if_t<std::is_floating_point_v<T>, int> = 0>
[[nodiscard]] inline BAASLogArgValue baas_make_log_value(T val) noexcept
{
    BAASLogArgValue out;
    out.kind = BAASLogFieldKind::DOUBLE;
    out.dbl = static_cast<double>(val);
    return out;
}

class BAASModuleLogger {
public:
    BAASModuleLogger() noexcept = default;

    [[nodiscard]] inline bool should_log(BAASLogLevel level) const noexcept
    {
        return level_ptr_ != nullptr &&
               static_cast<std::uint8_t>(level) >= level_ptr_->load(std::memory_order_relaxed);
    }

    [[nodiscard]] std::string_view target() const noexcept;

    template <typename... Args>
    inline void log(
            BAASLogLevel level,
            std::string_view event,
            const Args&... args
    ) const
    {
        static_assert(
                sizeof...(Args) % 2 == 0,
                "BAAS_LOG_* requires an even number of key-value arguments"
        );
        emit_kv_impl(
                level,
                event,
                std::forward_as_tuple(args...),
                std::make_index_sequence<sizeof...(Args) / 2>{}
        );
    }

    template <typename... Args>
    inline void log_throttled(
            BAASLogLevel level,
            std::uint64_t suppressed,
            std::string_view event,
            const Args&... args
    ) const
    {
        static_assert(sizeof...(Args) % 2 == 0, "BAAS_LOG_THROTTLED requires key-value pairs");
        emit_throttled_impl(
                level, suppressed, event, std::forward_as_tuple(args...),
                std::make_index_sequence<sizeof...(Args) / 2>{}
        );
    }

    template <typename... Args>
    [[nodiscard]] inline BAASModuleLogger with(const Args&... args) const
    {
        static_assert(
                sizeof...(Args) % 2 == 0,
                "BAASModuleLogger::with() requires an even number of key-value arguments"
        );
        return with_kv_impl(
                std::forward_as_tuple(args...),
                std::make_index_sequence<sizeof...(Args) / 2>{}
        );
    }

private:
    friend BAASModuleLogger baas_get_logger(std::string_view target);

    BAASModuleLogger(
            const std::atomic<std::uint8_t>* level_ptr,
            const BAASLogTargetNode* node,
            std::shared_ptr<const BAASLogBoundContext> bound
    ) noexcept;

    void emit_raw(
            BAASLogLevel level,
            std::string_view event,
            const BAASLogFieldView* fields,
            std::size_t field_count
    ) const noexcept;

    [[nodiscard]] BAASModuleLogger with_raw(
            const BAASLogFieldView* fields,
            std::size_t field_count
    ) const;

    template <std::size_t... Is, typename Tuple>
    inline void emit_kv_impl(
            BAASLogLevel level,
            std::string_view event,
            const Tuple& args,
            std::index_sequence<Is...>
    ) const
    {
        if constexpr (sizeof...(Is) == 0) {
            emit_raw(level, event, nullptr, 0);
        } else {
            std::array<BAASLogArgValue, sizeof...(Is)> vals{baas_make_log_value(std::get<2 * Is + 1>(args))...};
            std::array<BAASLogFieldView, sizeof...(Is)> views{vals[Is].to_view(baas_as_log_key(std::get<2 * Is>(args)))...};
            emit_raw(level, event, views.data(), views.size());
        }
    }

    template <std::size_t... Is, typename Tuple>
    inline void emit_throttled_impl(
            BAASLogLevel level,
            std::uint64_t suppressed,
            std::string_view event,
            const Tuple& args,
            std::index_sequence<Is...>
    ) const
    {
        if (suppressed == 0) {
            emit_kv_impl(level, event, args, std::index_sequence<Is...>{});
            return;
        }
        std::array<BAASLogArgValue, sizeof...(Is) + 1> vals{baas_make_log_value(std::get<2 * Is + 1>(args))..., baas_make_log_value(suppressed)};
        std::array<BAASLogFieldView, sizeof...(Is) + 1> views{vals[Is].to_view(baas_as_log_key(std::get<2 * Is>(args)))..., vals[sizeof...(Is)].to_view("suppressed")};
        emit_raw(level, event, views.data(), views.size());
    }

    template <std::size_t... Is, typename Tuple>
    [[nodiscard]] inline BAASModuleLogger with_kv_impl(
            const Tuple& args,
            std::index_sequence<Is...>
    ) const
    {
        if constexpr (sizeof...(Is) == 0) {
            return *this;
        } else {
            std::array<BAASLogArgValue, sizeof...(Is)> vals{baas_make_log_value(std::get<2 * Is + 1>(args))...};
            std::array<BAASLogFieldView, sizeof...(Is)> views{vals[Is].to_view(baas_as_log_key(std::get<2 * Is>(args)))...};
            return with_raw(views.data(), views.size());
        }
    }

    const std::atomic<std::uint8_t>* level_ptr_ = nullptr;
    const BAASLogTargetNode* node_ = nullptr;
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

#if defined(_MSVC_TRADITIONAL) && _MSVC_TRADITIONAL
#define BAAS_LOG_AT(logger, level, event, ...)                                            \
    do {                                                                                  \
        const auto& baas_log_ref_ = (logger);                                             \
        if (baas_log_ref_.should_log((level))) {                                          \
            baas_log_ref_.log((level), (event), ##__VA_ARGS__);                           \
        }                                                                                 \
    } while (false)

#define BAAS_LOG_THROTTLED(logger, interval_ms, level_token, event, ...)                  \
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
                        (event),                                                          \
                        ##__VA_ARGS__                                                     \
                );                                                                        \
            }                                                                             \
        }                                                                                 \
    } while (false)

#define BAAS_LOG_TRACE(logger, event, ...)                                                \
    BAAS_LOG_AT((logger), ::baas::BAASLogLevel::TRACE, (event), ##__VA_ARGS__)
#define BAAS_LOG_DEBUG(logger, event, ...)                                                \
    BAAS_LOG_AT((logger), ::baas::BAASLogLevel::DEBUG, (event), ##__VA_ARGS__)
#define BAAS_LOG_INFO(logger, event, ...)                                                 \
    BAAS_LOG_AT((logger), ::baas::BAASLogLevel::INFO, (event), ##__VA_ARGS__)
#define BAAS_LOG_WARN(logger, event, ...)                                                 \
    BAAS_LOG_AT((logger), ::baas::BAASLogLevel::WARN, (event), ##__VA_ARGS__)
#define BAAS_LOG_ERROR(logger, event, ...)                                                \
    BAAS_LOG_AT((logger), ::baas::BAASLogLevel::ERR, (event), ##__VA_ARGS__)
#define BAAS_LOG_CRIT(logger, event, ...)                                                 \
    BAAS_LOG_AT((logger), ::baas::BAASLogLevel::CRIT, (event), ##__VA_ARGS__)
#else
#define BAAS_LOG_AT(logger, level, event, ...)                                            \
    do {                                                                                  \
        const auto& baas_log_ref_ = (logger);                                             \
        if (baas_log_ref_.should_log((level))) {                                          \
            baas_log_ref_.log((level), (event) __VA_OPT__(, ) __VA_ARGS__);               \
        }                                                                                 \
    } while (false)

#define BAAS_LOG_THROTTLED(logger, interval_ms, level_token, event, ...)                  \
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
                        (event) __VA_OPT__(, ) __VA_ARGS__                                \
                );                                                                        \
            }                                                                             \
        }                                                                                 \
    } while (false)

#define BAAS_LOG_TRACE(logger, event, ...)                                                \
    BAAS_LOG_AT((logger), ::baas::BAASLogLevel::TRACE, (event) __VA_OPT__(, ) __VA_ARGS__)
#define BAAS_LOG_DEBUG(logger, event, ...)                                                \
    BAAS_LOG_AT((logger), ::baas::BAASLogLevel::DEBUG, (event) __VA_OPT__(, ) __VA_ARGS__)
#define BAAS_LOG_INFO(logger, event, ...)                                                 \
    BAAS_LOG_AT((logger), ::baas::BAASLogLevel::INFO, (event) __VA_OPT__(, ) __VA_ARGS__)
#define BAAS_LOG_WARN(logger, event, ...)                                                 \
    BAAS_LOG_AT((logger), ::baas::BAASLogLevel::WARN, (event) __VA_OPT__(, ) __VA_ARGS__)
#define BAAS_LOG_ERROR(logger, event, ...)                                                \
    BAAS_LOG_AT((logger), ::baas::BAASLogLevel::ERR, (event) __VA_OPT__(, ) __VA_ARGS__)
#define BAAS_LOG_CRIT(logger, event, ...)                                                 \
    BAAS_LOG_AT((logger), ::baas::BAASLogLevel::CRIT, (event) __VA_OPT__(, ) __VA_ARGS__)
#endif

#endif // BAAS_CPP_LOG_BAASMODULELOGGER_H_
