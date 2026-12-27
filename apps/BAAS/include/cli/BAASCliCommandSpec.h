#ifndef BAAS_CPP_CLI_BAASCLICOMMANDSPEC_H_
#define BAAS_CPP_CLI_BAASCLICOMMANDSPEC_H_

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

enum class BAASCliOptionKind : std::uint8_t { FLAG = 0, STRING = 1, ENUM = 2, INT64 = 3, UINT64 = 4 };
enum class BAASCliOptionGroupId : std::uint8_t { GENERAL = 0, LOGGING = 1, CONTROL_HANDLE = 2, OCR_CLIENT = 3, WORKFLOW = 4, NETWORK = 5 };

struct BAASCliOptionSpec {
    std::string_view long_name;
    BAASCliOptionKind kind = BAASCliOptionKind::STRING;
    BAASCliOptionGroupId group = BAASCliOptionGroupId::GENERAL;
    std::string_view value_name;
    std::string_view default_text;
    std::string_view description;
    bool required = false;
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
    std::span<const BAASCliCommandSpec> subcommands{};
    std::span<const std::string_view> capabilities{};
    BAASCliValidateFn validate_fn = nullptr;
    int cli_error_exit_code = 2;
    bool is_default_legacy_target = false;

    [[nodiscard]] constexpr bool is_group() const noexcept { return !subcommands.empty(); }
};

// Reusable plain-struct option groups composed into per-command option structs.
struct BAASProjectDirOptions { std::string project_dir; };
struct BAASJsonOutputOptions { bool json = false; };
struct BAASLoggingOptions {
    std::string log_mode = "stderr";
    std::string log_format = "text";
    std::string log_dir;
    std::string log_level = "info";
    bool has_log_mode = false;
    bool has_log_format = false;
    bool has_log_level = false;
};
struct BAASSupervisionOptions { int parent_pid = 0; bool has_parent_pid = false; };
struct BAASControlHandleOptions {
    std::uint64_t control_in_handle = 0;
    std::uint64_t control_out_handle = 0;
    int control_in_fd = -1;
    int control_out_fd = -1;
    std::string control_mode = "legacy_v1_stdio";
};
struct BAASOcrClientOptions { std::string ocr_server; std::string server_url; std::string runtime_file; };

// Compact constexpr option spec builders.
constexpr BAASCliOptionSpec baas_opt_flag(
        std::string_view name, BAASCliOptionGroupId group, std::string_view desc,
        std::span<const std::string_view> excludes = {}
) noexcept
{
    return {.long_name = name, .kind = BAASCliOptionKind::FLAG, .group = group, .description = desc, .excludes = excludes};
}

constexpr BAASCliOptionSpec baas_opt_str(
        std::string_view name, BAASCliOptionGroupId group, std::string_view val, std::string_view desc,
        std::string_view def = {}, bool req = false, std::span<const std::string_view> excludes = {}
) noexcept
{
    return {.long_name = name, .kind = BAASCliOptionKind::STRING, .group = group, .value_name = val, .default_text = def, .description = desc, .required = req, .excludes = excludes};
}

constexpr BAASCliOptionSpec baas_opt_enum(
        std::string_view name, BAASCliOptionGroupId group, std::string_view val, std::string_view def,
        std::string_view desc, std::span<const std::string_view> allowed
) noexcept
{
    return {.long_name = name, .kind = BAASCliOptionKind::ENUM, .group = group, .value_name = val, .default_text = def, .description = desc, .allowed_values = allowed};
}

constexpr BAASCliOptionSpec baas_opt_i64(
        std::string_view name, BAASCliOptionGroupId group, std::string_view val, std::string_view def,
        std::string_view desc, std::int64_t lo, std::int64_t hi,
        std::span<const std::string_view> excludes = {}, std::span<const std::string_view> needs = {}
) noexcept
{
    return {.long_name = name, .kind = BAASCliOptionKind::INT64, .group = group, .value_name = val, .default_text = def, .description = desc, .min_i64 = lo, .max_i64 = hi, .excludes = excludes, .needs = needs};
}

constexpr BAASCliOptionSpec baas_opt_u64(
        std::string_view name, BAASCliOptionGroupId group, std::string_view val, std::string_view desc,
        std::uint64_t lo, std::uint64_t hi,
        std::span<const std::string_view> excludes = {}, std::span<const std::string_view> needs = {}
) noexcept
{
    return {.long_name = name, .kind = BAASCliOptionKind::UINT64, .group = group, .value_name = val, .description = desc, .min_u64 = lo, .max_u64 = hi, .excludes = excludes, .needs = needs};
}

inline constexpr std::array<std::string_view, 4> kBAASLogModes = {"stderr", "file", "null", "stderr_and_file"};
inline constexpr std::array<std::string_view, 2> kBAASLogFormats = {"text", "json"};
inline constexpr std::array<std::string_view, 7> kBAASLogLevels = {"trace", "debug", "info", "warn", "error", "crit", "off"};
inline constexpr std::array<std::string_view, 3> kBAASControlModes = {"inherited_handles", "guarded_stdio", "legacy_v1_stdio"};
inline constexpr std::array<std::string_view, 1> kBAASNeedsOutHandle = {"--control-out-handle"};
inline constexpr std::array<std::string_view, 1> kBAASNeedsInHandle = {"--control-in-handle"};
inline constexpr std::array<std::string_view, 2> kBAASExclFds = {"--control-in-fd", "--control-out-fd"};
inline constexpr std::array<std::string_view, 1> kBAASNeedsOutFd = {"--control-out-fd"};
inline constexpr std::array<std::string_view, 1> kBAASNeedsInFd = {"--control-in-fd"};
inline constexpr std::array<std::string_view, 2> kBAASExclHandles = {"--control-in-handle", "--control-out-handle"};

// Exclude INVALID_HANDLE_VALUE ((uintptr_t)-1) and values exceeding platform pointer width.
inline constexpr std::uint64_t kBAASMaxControlHandle =
        static_cast<std::uint64_t>((std::numeric_limits<std::uintptr_t>::max)()) - 1;

inline constexpr BAASCliOptionSpec kBAASOptProjectDir = baas_opt_str("--project-dir", BAASCliOptionGroupId::GENERAL, "<dir>", "Override BAAS runtime root directory");
inline constexpr BAASCliOptionSpec kBAASOptJson = baas_opt_flag("--json", BAASCliOptionGroupId::GENERAL, "Emit machine-readable JSON output");
inline constexpr BAASCliOptionSpec kBAASOptLogMode = baas_opt_enum("--log-mode", BAASCliOptionGroupId::LOGGING, "<mode>", "stderr", "Logging destination mode", kBAASLogModes);
inline constexpr BAASCliOptionSpec kBAASOptLogFormat = baas_opt_enum("--log-format", BAASCliOptionGroupId::LOGGING, "<format>", "text", "Logging serialization format", kBAASLogFormats);
inline constexpr BAASCliOptionSpec kBAASOptLogDir = baas_opt_str("--log-dir", BAASCliOptionGroupId::LOGGING, "<dir>", "Directory for structured JSONL log files");
inline constexpr BAASCliOptionSpec kBAASOptLogLevel = baas_opt_enum("--log-level", BAASCliOptionGroupId::LOGGING, "<level>", "info", "Minimum structured log level", kBAASLogLevels);
inline constexpr BAASCliOptionSpec kBAASOptParentPid = baas_opt_i64("--parent-pid", BAASCliOptionGroupId::GENERAL, "<pid>", {}, "Stop automatically if parent process exits", 1, 2147483647);
inline constexpr BAASCliOptionSpec kBAASOptControlInHandle = baas_opt_u64("--control-in-handle", BAASCliOptionGroupId::CONTROL_HANDLE, "<handle>", "Win32 inherited read handle for control channel", 1, kBAASMaxControlHandle, kBAASExclFds, kBAASNeedsOutHandle);
inline constexpr BAASCliOptionSpec kBAASOptControlOutHandle = baas_opt_u64("--control-out-handle", BAASCliOptionGroupId::CONTROL_HANDLE, "<handle>", "Win32 inherited write handle for control channel", 1, kBAASMaxControlHandle, kBAASExclFds, kBAASNeedsInHandle);
inline constexpr BAASCliOptionSpec kBAASOptControlInFd = baas_opt_i64("--control-in-fd", BAASCliOptionGroupId::CONTROL_HANDLE, "<fd>", {}, "POSIX inherited read fd for control channel", 0, 2147483647, kBAASExclHandles, kBAASNeedsOutFd);
inline constexpr BAASCliOptionSpec kBAASOptControlOutFd = baas_opt_i64("--control-out-fd", BAASCliOptionGroupId::CONTROL_HANDLE, "<fd>", {}, "POSIX inherited write fd for control channel", 0, 2147483647, kBAASExclHandles, kBAASNeedsInFd);
inline constexpr BAASCliOptionSpec kBAASOptControlMode = baas_opt_enum("--control-mode", BAASCliOptionGroupId::CONTROL_HANDLE, "<mode>", "legacy_v1_stdio", "Control channel transport mode", kBAASControlModes);
inline constexpr BAASCliOptionSpec kBAASOptRuntimeFile = baas_opt_str("--runtime-file", BAASCliOptionGroupId::OCR_CLIENT, "<path>", "Path to managed OCR server runtime JSON file");
inline constexpr BAASCliOptionSpec kBAASOptOcrServer = baas_opt_str("--ocr-server", BAASCliOptionGroupId::OCR_CLIENT, "<url>", "Loopback URL of remote OCR server");
inline constexpr BAASCliOptionSpec kBAASOptServerUrl = baas_opt_str("--server-url", BAASCliOptionGroupId::OCR_CLIENT, "<url>", "Loopback URL of remote OCR server");

BAAS_NAMESPACE_END

#endif // BAAS_CPP_CLI_BAASCLICOMMANDSPEC_H_
