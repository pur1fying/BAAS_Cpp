#ifndef BAAS_CPP_CLI_BAASCLICORE_H_
#define BAAS_CPP_CLI_BAASCLICORE_H_

#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "cli/BAASCliArgs.h"
#include "cli/BAASCliCommandSpec.h"
#include "core_defines.h"

BAAS_NAMESPACE_BEGIN

enum class BAASCliParseStatus : std::uint8_t { OK = 0, HELP = 1, ERR = 2 };

using BAASCliValue = std::variant<bool, std::int64_t, std::uint64_t, std::string>;

struct BAASCliBoundEntry {
    std::string_view key;
    BAASCliValue value;
};

struct BAASCliParseResult {
    BAASCliParseStatus status = BAASCliParseStatus::OK;
    std::string command_id;
    bool legacy_invocation = false;
    int exit_code = 0;
    std::string error_message;
    std::string help_text;
    std::vector<BAASCliBoundEntry> values;
    std::vector<std::string> positionals;

    [[nodiscard]] bool ok() const noexcept { return status == BAASCliParseStatus::OK; }
    [[nodiscard]] bool is_help() const noexcept { return status == BAASCliParseStatus::HELP; }
    [[nodiscard]] bool has_option(std::string_view long_name) const noexcept;
    [[nodiscard]] std::string string_value(std::string_view long_name, std::string_view fallback = {}) const;
    [[nodiscard]] std::int64_t i64_value(std::string_view long_name, std::int64_t fallback = 0) const noexcept;
    [[nodiscard]] std::uint64_t u64_value(std::string_view long_name, std::uint64_t fallback = 0) const noexcept;
    [[nodiscard]] bool flag_value(std::string_view long_name) const noexcept;
};

// Registered command metadata queries (zero raw pointers).
[[nodiscard]] std::span<const std::reference_wrapper<const BAASCliCommandSpec>> baas_cli_root_commands() noexcept;
[[nodiscard]] std::vector<std::string_view> baas_cli_collect_capabilities();
[[nodiscard]] std::vector<std::string_view> baas_cli_collect_leaf_command_paths();

// Full exception-free CLI parsing entrypoints.
// baas_cli_parse_os prefers GetCommandLineW() on Windows (argc/argv is fallback-only).
[[nodiscard]] BAASCliParseResult baas_cli_parse(const std::vector<std::string>& utf8_args, std::string_view program_name = "BAAS_APP") noexcept;
[[nodiscard]] BAASCliParseResult baas_cli_parse_os(int argc, char** argv, std::string_view program_name = "BAAS_APP") noexcept;
[[nodiscard]] BAASCliParseResult baas_cli_parse_for_spec(
        const BAASCliCommandSpec& spec,
        const std::vector<std::string>& utf8_args,
        std::size_t first_arg_index,
        std::string_view program_name,
        bool omit_command_path = false,
        std::string_view ignored_legacy_flag = {}
) noexcept;

// Shared control-handle binder & validator.
[[nodiscard]] bool baas_bind_control_handle_options(
        const BAASCliParseResult& parsed,
        BAASControlHandleOptions& out,
        std::string& error
);
[[nodiscard]] bool baas_validate_control_handle_options(
        const BAASCliParseResult& parsed,
        std::string& error
);

BAAS_NAMESPACE_END

#endif // BAAS_CPP_CLI_BAASCLICORE_H_
