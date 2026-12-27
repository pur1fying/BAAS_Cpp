#ifndef BAAS_CPP_APPS_BAAS_CLI_BAASCLICOMMANDSPEC_H_
#define BAAS_CPP_APPS_BAAS_CLI_BAASCLICOMMANDSPEC_H_

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <string>
#include <string_view>

#include "core_defines.h"

BAAS_NAMESPACE_BEGIN

struct BAASCliParseResult;

enum class BAASCliOptionKind : std::uint8_t {
    FLAG = 0,
    STRING = 1,
    ENUM = 2,
    INT64 = 3,
    UINT64 = 4
};

enum class BAASCliOptionGroupId : std::uint8_t {
    NONE = 0,
    GENERAL = 1,
    PROJECT_DIR = 2,
    JSON_OUTPUT = 3,
    LOGGING = 4,
    SUPERVISION = 5,
    CONTROL_HANDLE = 6,
    OCR_CLIENT = 7,
    WORKFLOW = 8,
    NETWORK = 9
};

struct BAASCliOptionSpec {
    std::string_view long_name;
    char short_name = '\0';
    BAASCliOptionKind kind = BAASCliOptionKind::STRING;
    BAASCliOptionGroupId group = BAASCliOptionGroupId::GENERAL;
    std::string_view value_name;
    std::string_view default_text;
    std::string_view description;
    bool required = false;
    bool allow_empty_value = false;
    bool sensitive = false;
    std::int64_t min_i64 = 0;
    std::int64_t max_i64 = 0;
    std::uint64_t min_u64 = 0;
    std::uint64_t max_u64 = 0;
    std::span<const std::string_view> allowed_values{};
    std::span<const std::string_view> excludes{};
    std::span<const std::string_view> needs{};
};

struct BAASCliPositionalSpec {
    std::string_view name;
    std::string_view description;
    std::size_t min_count = 0;
    std::size_t max_count = 0;
    std::span<const std::string_view> excludes_options{};
    bool required_unless_excluded = false;
};

using BAASCliValidateFn = bool (*)(const BAASCliParseResult& parsed, std::string& error);

struct BAASCliCommandSpec {
    std::string_view id;
    std::string_view name;
    std::string_view full_path;
    std::string_view summary;
    std::string_view description;
    std::string_view usage_override;
    std::span<const std::string_view> aliases{};
    std::span<const BAASCliOptionSpec> options{};
    BAASCliPositionalSpec positionals{};
    std::span<const BAASCliCommandSpec* const> subcommands{};
    std::span<const std::string_view> capabilities{};
    BAASCliValidateFn validate_fn = nullptr;
    int cli_error_exit_code = 2;
    bool supports_legacy_flag = false;
    bool is_default_legacy_target = false;

    [[nodiscard]] constexpr bool is_group() const noexcept
    {
        return !subcommands.empty();
    }
};

// Reusable plain-struct option groups composed into per-command option structs.
struct BAASProjectDirOptions {
    std::string project_dir;
};

struct BAASJsonOutputOptions {
    bool json = false;
};

struct BAASLoggingOptions {
    std::string log_mode = "stderr";
    std::string log_format = "text";
    std::string log_dir;
    std::string log_level = "info";
    bool has_log_mode = false;
    bool has_log_format = false;
    bool has_log_dir = false;
    bool has_log_level = false;
};

struct BAASSupervisionOptions {
    int parent_pid = 0;
    bool has_parent_pid = false;
};

struct BAASControlHandleOptions {
    std::uint64_t control_in_handle = 0;
    std::uint64_t control_out_handle = 0;
    int control_in_fd = -1;
    int control_out_fd = -1;
    std::string control_mode = "legacy_v1_stdio";
    bool has_control_in_handle = false;
    bool has_control_out_handle = false;
    bool has_control_in_fd = false;
    bool has_control_out_fd = false;
    bool has_control_mode = false;
};

struct BAASOcrClientOptions {
    std::string ocr_server;
    std::string server_url;
    std::string runtime_file;
};

// Shared constexpr enum tables and reusable option specs (single source of truth).
inline constexpr std::array<std::string_view, 4> kBAASLogModes = {
    "stderr",
    "file",
    "null",
    "stderr_and_file"
};

inline constexpr std::array<std::string_view, 2> kBAASLogFormats = {
    "text",
    "json"
};

inline constexpr std::array<std::string_view, 7> kBAASLogLevels = {
    "trace",
    "debug",
    "info",
    "warn",
    "error",
    "crit",
    "off"
};

inline constexpr std::array<std::string_view, 3> kBAASControlModes = {
    "inherited_handles",
    "guarded_stdio",
    "legacy_v1_stdio"
};

inline constexpr std::array<std::string_view, 1> kBAASNeedsControlOutHandle = {
    "--control-out-handle"
};

inline constexpr std::array<std::string_view, 1> kBAASNeedsControlInHandle = {
    "--control-in-handle"
};

inline constexpr std::array<std::string_view, 2> kBAASExcludesControlFds = {
    "--control-in-fd",
    "--control-out-fd"
};

inline constexpr std::array<std::string_view, 1> kBAASNeedsControlOutFd = {
    "--control-out-fd"
};

inline constexpr std::array<std::string_view, 1> kBAASNeedsControlInFd = {
    "--control-in-fd"
};

inline constexpr std::array<std::string_view, 2> kBAASExcludesControlHandles = {
    "--control-in-handle",
    "--control-out-handle"
};

inline constexpr BAASCliOptionSpec kBAASOptProjectDir = {
    .long_name = "--project-dir",
    .kind = BAASCliOptionKind::STRING,
    .group = BAASCliOptionGroupId::PROJECT_DIR,
    .value_name = "<dir>",
    .description = "Override BAAS runtime root directory"
};

inline constexpr BAASCliOptionSpec kBAASOptJson = {
    .long_name = "--json",
    .kind = BAASCliOptionKind::FLAG,
    .group = BAASCliOptionGroupId::JSON_OUTPUT,
    .description = "Emit machine-readable JSON output"
};

inline constexpr BAASCliOptionSpec kBAASOptLogMode = {
    .long_name = "--log-mode",
    .kind = BAASCliOptionKind::ENUM,
    .group = BAASCliOptionGroupId::LOGGING,
    .value_name = "<mode>",
    .default_text = "stderr",
    .description = "Logging destination mode",
    .allowed_values = kBAASLogModes
};

inline constexpr BAASCliOptionSpec kBAASOptLogFormat = {
    .long_name = "--log-format",
    .kind = BAASCliOptionKind::ENUM,
    .group = BAASCliOptionGroupId::LOGGING,
    .value_name = "<format>",
    .default_text = "text",
    .description = "Logging serialization format",
    .allowed_values = kBAASLogFormats
};

inline constexpr BAASCliOptionSpec kBAASOptLogDir = {
    .long_name = "--log-dir",
    .kind = BAASCliOptionKind::STRING,
    .group = BAASCliOptionGroupId::LOGGING,
    .value_name = "<dir>",
    .description = "Directory for structured JSONL log files"
};

inline constexpr BAASCliOptionSpec kBAASOptLogLevel = {
    .long_name = "--log-level",
    .kind = BAASCliOptionKind::ENUM,
    .group = BAASCliOptionGroupId::LOGGING,
    .value_name = "<level>",
    .default_text = "info",
    .description = "Minimum structured log level",
    .allowed_values = kBAASLogLevels
};

inline constexpr BAASCliOptionSpec kBAASOptParentPid = {
    .long_name = "--parent-pid",
    .kind = BAASCliOptionKind::INT64,
    .group = BAASCliOptionGroupId::SUPERVISION,
    .value_name = "<pid>",
    .description = "Stop automatically if parent process exits",
    .min_i64 = 1,
    .max_i64 = 2147483647
};

inline constexpr BAASCliOptionSpec kBAASOptControlInHandle = {
    .long_name = "--control-in-handle",
    .kind = BAASCliOptionKind::UINT64,
    .group = BAASCliOptionGroupId::CONTROL_HANDLE,
    .value_name = "<handle>",
    .description = "Win32 inherited read handle for control channel",
    .min_u64 = 1,
    .max_u64 = (std::numeric_limits<std::uint64_t>::max)(),
    .excludes = kBAASExcludesControlFds,
    .needs = kBAASNeedsControlOutHandle
};

inline constexpr BAASCliOptionSpec kBAASOptControlOutHandle = {
    .long_name = "--control-out-handle",
    .kind = BAASCliOptionKind::UINT64,
    .group = BAASCliOptionGroupId::CONTROL_HANDLE,
    .value_name = "<handle>",
    .description = "Win32 inherited write handle for control channel",
    .min_u64 = 1,
    .max_u64 = (std::numeric_limits<std::uint64_t>::max)(),
    .excludes = kBAASExcludesControlFds,
    .needs = kBAASNeedsControlInHandle
};

inline constexpr BAASCliOptionSpec kBAASOptControlInFd = {
    .long_name = "--control-in-fd",
    .kind = BAASCliOptionKind::INT64,
    .group = BAASCliOptionGroupId::CONTROL_HANDLE,
    .value_name = "<fd>",
    .description = "POSIX inherited read fd for control channel",
    .min_i64 = 0,
    .max_i64 = 2147483647,
    .excludes = kBAASExcludesControlHandles,
    .needs = kBAASNeedsControlOutFd
};

inline constexpr BAASCliOptionSpec kBAASOptControlOutFd = {
    .long_name = "--control-out-fd",
    .kind = BAASCliOptionKind::INT64,
    .group = BAASCliOptionGroupId::CONTROL_HANDLE,
    .value_name = "<fd>",
    .description = "POSIX inherited write fd for control channel",
    .min_i64 = 0,
    .max_i64 = 2147483647,
    .excludes = kBAASExcludesControlHandles,
    .needs = kBAASNeedsControlInFd
};

inline constexpr BAASCliOptionSpec kBAASOptControlMode = {
    .long_name = "--control-mode",
    .kind = BAASCliOptionKind::ENUM,
    .group = BAASCliOptionGroupId::CONTROL_HANDLE,
    .value_name = "<mode>",
    .default_text = "legacy_v1_stdio",
    .description = "Control channel transport mode",
    .allowed_values = kBAASControlModes
};

inline constexpr BAASCliOptionSpec kBAASOptRuntimeFile = {
    .long_name = "--runtime-file",
    .kind = BAASCliOptionKind::STRING,
    .group = BAASCliOptionGroupId::OCR_CLIENT,
    .value_name = "<path>",
    .description = "Path to managed OCR server runtime JSON file"
};

inline constexpr BAASCliOptionSpec kBAASOptOcrServer = {
    .long_name = "--ocr-server",
    .kind = BAASCliOptionKind::STRING,
    .group = BAASCliOptionGroupId::OCR_CLIENT,
    .value_name = "<url>",
    .description = "Loopback URL of remote OCR server"
};

inline constexpr BAASCliOptionSpec kBAASOptServerUrl = {
    .long_name = "--server-url",
    .kind = BAASCliOptionKind::STRING,
    .group = BAASCliOptionGroupId::OCR_CLIENT,
    .value_name = "<url>",
    .description = "Loopback URL of remote OCR server"
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_APPS_BAAS_CLI_BAASCLICOMMANDSPEC_H_
