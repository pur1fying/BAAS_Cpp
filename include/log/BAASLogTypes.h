#ifndef BAAS_CPP_LOG_BAASLOGTYPES_H_
#define BAAS_CPP_LOG_BAASLOGTYPES_H_

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include "core_defines.h"

BAAS_NAMESPACE_BEGIN

enum class BAASLogLevel : std::uint8_t {
    TRACE = 0,
    DEBUG = 1,
    INFO = 2,
    WARN = 3,
    ERR = 4,
    CRIT = 5,
    OFF = 6
};

enum class BAASLogMode : std::uint8_t {
    NULL_SINK = 0,
    STDERR_ONLY = 1,
    FILE_ONLY = 2,
    STDERR_AND_FILE = 3
};

enum class BAASLogFormat : std::uint8_t {
    JSONL = 0,
    TEXT = 1
};

enum class BAASLogOverflowPolicy : std::uint8_t {
    OVERRUN_OLDEST = 0,
    BLOCK = 1
};

enum class BAASLogFieldKind : std::uint8_t {
    STRING = 0,
    INT64 = 1,
    UINT64 = 2,
    DOUBLE = 3,
    BOOL = 4
};

struct BAASLogFieldView {
    std::string_view key;
    union {
        std::string_view str_val{};
        std::int64_t i64_val;
        std::uint64_t u64_val;
        double dbl_val;
        bool bool_val;
    };
    BAASLogFieldKind kind = BAASLogFieldKind::STRING;
};

struct BAASLogRetentionConfig {
    std::uint32_t max_age_days = 7;
    std::uint64_t max_total_bytes = 100ULL * 1024ULL * 1024ULL;
    std::size_t max_files = 50;
};

using BAASLogClockFn = std::function<std::chrono::system_clock::time_point()>;

struct BAASLogConfig {
    BAASLogMode mode = BAASLogMode::NULL_SINK;
    BAASLogFormat stderr_format = BAASLogFormat::JSONL;
    BAASLogFormat file_format = BAASLogFormat::JSONL;
    BAASLogLevel default_level = BAASLogLevel::INFO;
    BAASLogLevel stderr_level = BAASLogLevel::TRACE;
    BAASLogLevel file_level = BAASLogLevel::TRACE;
    std::filesystem::path log_dir;
    std::string role = "app";
    std::string config_id;
    std::string run_id;
    std::size_t async_queue_size = 8192;
    BAASLogOverflowPolicy overflow_policy = BAASLogOverflowPolicy::OVERRUN_OLDEST;
    std::size_t max_file_size_bytes = 10U * 1024U * 1024U;
    std::size_t max_rotated_files = 4;
    std::size_t ringbuffer_capacity = 512;
    BAASLogRetentionConfig retention;
    std::vector<std::string> redact_secrets;
    bool redact_env_ipc_token = true;
    bool sweep_on_init = true;
    BAASLogClockFn clock_fn;
};

[[nodiscard]] std::string_view baas_log_level_name(BAASLogLevel level) noexcept;

[[nodiscard]] bool baas_try_parse_log_level(
        std::string_view text,
        BAASLogLevel& out
) noexcept;

BAAS_NAMESPACE_END

#endif // BAAS_CPP_LOG_BAASLOGTYPES_H_
