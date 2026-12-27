#ifndef BAAS_CPP_APPS_BAAS_CLI_BAASCHECKCOMMAND_H_
#define BAAS_CPP_APPS_BAAS_CLI_BAASCHECKCOMMAND_H_

#include <string>
#include <string_view>
#include <vector>

#include "cli/BAASCliCore.h"
#include "core_defines.h"

BAAS_NAMESPACE_BEGIN

struct BAASCheckOptions {
    std::string server;
    std::string language;
    std::string error_mode = "all";
    bool use_stdin = false;
    std::string workflow_file;
};

[[nodiscard]] const BAASCliCommandSpec& baas_check_command_spec() noexcept;

[[nodiscard]] bool baas_bind_check_options(
        const BAASCliParseResult& parsed,
        BAASCheckOptions& out,
        std::string& error
);

// Standalone entrypoint shared by `baas_workflow_check` (zero OpenCV, zero simdutf).
[[nodiscard]] BAASCliParseResult baas_parse_standalone_check_args(
        const std::vector<std::string>& utf8_args,
        std::string_view program_name = "baas_workflow_check"
) noexcept;

BAAS_NAMESPACE_END

#endif // BAAS_CPP_APPS_BAAS_CLI_BAASCHECKCOMMAND_H_
