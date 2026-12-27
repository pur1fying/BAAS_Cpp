#ifndef BAAS_CPP_APPS_BAAS_CLI_BAASCLICORE_H_
#define BAAS_CPP_APPS_BAAS_CLI_BAASCLICORE_H_

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include "cli/BAASCliCommandSpec.h"
#include "core_defines.h"

BAAS_NAMESPACE_BEGIN

struct BAASCliUtfResult {
    bool ok = true;
    std::size_t error_offset = 0;
    std::string error_code = "SUCCESS";
};

struct BAASCliArgCollectResult {
    bool ok = true;
    std::vector<std::string> args;
    std::size_t failed_arg_index = 0;
    std::string error_message;
};

enum class BAASCliParseStatus : std::uint8_t {
    OK = 0,
    HELP = 1,
    ERR = 2
};

struct BAASCliBoundValue {
    std::string raw_string;
    std::int64_t i64_value = 0;
    std::uint64_t u64_value = 0;
    bool bool_value = false;
    BAASCliOptionKind kind = BAASCliOptionKind::STRING;
};

struct BAASCliParseResult {
    BAASCliParseStatus status = BAASCliParseStatus::OK;
    const BAASCliCommandSpec* command_spec = nullptr;
    std::string command_id;
    bool legacy_invocation = false;
    std::string legacy_source;
    int exit_code = 0;
    std::string error_message;
    std::string help_text;
    std::map<std::string, BAASCliBoundValue> values;
    std::vector<std::string> positionals;
    std::vector<std::string> normalized_args;

    [[nodiscard]] bool ok() const noexcept
    {
        return status == BAASCliParseStatus::OK;
    }

    [[nodiscard]] bool is_help() const noexcept
    {
        return status == BAASCliParseStatus::HELP;
    }

    [[nodiscard]] bool has_option(std::string_view long_name) const;

    [[nodiscard]] std::string string_value(
            std::string_view long_name,
            std::string_view fallback = {}
    ) const;

    [[nodiscard]] std::int64_t i64_value(
            std::string_view long_name,
            std::int64_t fallback = 0
    ) const;

    [[nodiscard]] std::uint64_t u64_value(
            std::string_view long_name,
            std::uint64_t fallback = 0
    ) const;

    [[nodiscard]] bool flag_value(std::string_view long_name) const;
};

// Stage 1: Exception-free, zero-simdutf UTF-8/UTF-16 argument collection & path helpers.
[[nodiscard]] BAASCliUtfResult baas_cli_validate_utf8(std::string_view input) noexcept;

[[nodiscard]] BAASCliUtfResult baas_cli_utf16_to_utf8(
        std::u16string_view input,
        std::string& out
);

[[nodiscard]] bool baas_cli_try_utf8_to_path(
        std::string_view utf8,
        std::filesystem::path& out
);

[[nodiscard]] std::string baas_cli_path_to_utf8(const std::filesystem::path& path);

[[nodiscard]] std::filesystem::path baas_cli_resolve_project_dir(
        const std::filesystem::path& explicit_dir
);

[[nodiscard]] BAASCliArgCollectResult baas_collect_utf8_args(
        int argc,
        char** argv
) noexcept;

[[nodiscard]] BAASCliArgCollectResult baas_collect_utf8_args_from_utf8(
        const std::vector<std::string>& raw_args
) noexcept;

[[nodiscard]] BAASCliArgCollectResult baas_collect_utf8_args_from_utf16(
        const std::vector<std::u16string>& wide_args
) noexcept;

// Full 6-stage exception-free CLI parsing entrypoints.
[[nodiscard]] BAASCliParseResult baas_cli_parse(
        const std::vector<std::string>& utf8_args,
        std::string_view program_name = "BAAS_APP"
) noexcept;

[[nodiscard]] BAASCliParseResult baas_cli_parse_os(
        int argc,
        char** argv,
        std::string_view program_name = "BAAS_APP"
) noexcept;

[[nodiscard]] BAASCliParseResult baas_cli_parse_for_spec(
        const BAASCliCommandSpec& spec,
        const std::vector<std::string>& utf8_args,
        std::size_t first_arg_index,
        std::string_view program_name,
        bool omit_command_path = false
) noexcept;

// Shared option group binders (reused across commands without duplication).
void baas_bind_project_dir_options(
        const BAASCliParseResult& parsed,
        BAASProjectDirOptions& out
);

void baas_bind_json_output_options(
        const BAASCliParseResult& parsed,
        BAASJsonOutputOptions& out
);

void baas_bind_logging_options(
        const BAASCliParseResult& parsed,
        BAASLoggingOptions& out
);

void baas_bind_supervision_options(
        const BAASCliParseResult& parsed,
        BAASSupervisionOptions& out
);

[[nodiscard]] bool baas_bind_control_handle_options(
        const BAASCliParseResult& parsed,
        BAASControlHandleOptions& out,
        std::string& error
);

[[nodiscard]] bool baas_validate_control_handle_options(
        const BAASCliParseResult& parsed,
        std::string& error
);

void baas_bind_ocr_client_options(
        const BAASCliParseResult& parsed,
        BAASOcrClientOptions& out
);

BAAS_NAMESPACE_END

#endif // BAAS_CPP_APPS_BAAS_CLI_BAASCLICORE_H_
