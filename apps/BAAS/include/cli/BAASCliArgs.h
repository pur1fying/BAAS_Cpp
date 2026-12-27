#ifndef BAAS_CPP_CLI_BAASCLIARGS_H_
#define BAAS_CPP_CLI_BAASCLIARGS_H_

#include <cstddef>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include "core_defines.h"

BAAS_NAMESPACE_BEGIN

struct BAASCliUtfResult {
    bool ok = true;
    std::size_t error_offset = 0;
    std::string_view error_code = "SUCCESS";
};

struct BAASCliArgCollectResult {
    bool ok = true;
    std::vector<std::string> args;
    std::size_t failed_arg_index = 0;
    std::string failed_command_hint;
    std::string error_message;
};

// Stage 1: Exception-free, zero-simdutf UTF-8/UTF-16 validation & path helpers (rejects NUL).
[[nodiscard]] BAASCliUtfResult baas_cli_validate_utf8(std::string_view input) noexcept;
[[nodiscard]] std::string baas_cli_sanitize_utf8(std::string_view input);
[[nodiscard]] BAASCliUtfResult baas_cli_utf16_to_utf8(std::u16string_view input, std::string& out);
[[nodiscard]] bool baas_cli_try_utf8_to_path(std::string_view utf8, std::filesystem::path& out);
[[nodiscard]] std::string baas_cli_path_to_utf8(const std::filesystem::path& path);
[[nodiscard]] std::filesystem::path baas_cli_resolve_project_dir(const std::filesystem::path& explicit_dir);

// Collects OS argv as strict UTF-8. On Windows, prefers GetCommandLineW() via CommandLineToArgvW
// and treats argc/argv as fallback-only; pass synthetic args to baas_collect_utf8_args_from_utf8.
[[nodiscard]] BAASCliArgCollectResult baas_collect_utf8_args(int argc, char** argv) noexcept;
[[nodiscard]] BAASCliArgCollectResult baas_collect_utf8_args_from_utf8(const std::vector<std::string>& raw_args) noexcept;
[[nodiscard]] BAASCliArgCollectResult baas_collect_utf8_args_from_utf16(const std::vector<std::u16string>& wide_args) noexcept;

BAAS_NAMESPACE_END

#endif // BAAS_CPP_CLI_BAASCLIARGS_H_
