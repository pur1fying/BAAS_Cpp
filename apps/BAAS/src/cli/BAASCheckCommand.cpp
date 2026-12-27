#include "cli/BAASCheckCommand.h"

#include <array>

BAAS_NAMESPACE_BEGIN

namespace {

constexpr std::array<std::string_view, 2> kCheckErrorModes = {
    "all",
    "first"
};

constexpr std::array<std::string_view, 1> kCheckPositionalExcludes = {
    "--stdin"
};

constexpr std::array<BAASCliOptionSpec, 4> kCheckOptions = {
    BAASCliOptionSpec{
        .long_name = "--server",
        .kind = BAASCliOptionKind::STRING,
        .group = BAASCliOptionGroupId::WORKFLOW,
        .value_name = "<CN|JP|Global>",
        .description = "Target game server profile",
        .required = true
    },
    BAASCliOptionSpec{
        .long_name = "--language",
        .kind = BAASCliOptionKind::STRING,
        .group = BAASCliOptionGroupId::WORKFLOW,
        .value_name = "<lang>",
        .description = "Target game language profile (zh-cn|ja-jp|en-us|zh-tw|ko-kr)",
        .required = true
    },
    BAASCliOptionSpec{
        .long_name = "--error-mode",
        .kind = BAASCliOptionKind::ENUM,
        .group = BAASCliOptionGroupId::WORKFLOW,
        .value_name = "<all|first>",
        .default_text = "all",
        .description = "Diagnostic collection mode",
        .allowed_values = kCheckErrorModes
    },
    BAASCliOptionSpec{
        .long_name = "--stdin",
        .kind = BAASCliOptionKind::FLAG,
        .group = BAASCliOptionGroupId::WORKFLOW,
        .description = "Read workflow JSON bytes from stdin instead of <file>"
    }
};

constexpr BAASCliCommandSpec kCheckCommandSpec = {
    .id = "check",
    .name = "check",
    .full_path = "check",
    .summary = "Validate an auto-fight workflow offline without device initialization",
    .description = "Parse and validate an auto-fight workflow JSON file or stdin stream against Workflow Core.",
    .usage_override = "--server <CN|JP|Global> --language <lang> [--error-mode all|first] [--stdin | <file>]",
    .options = kCheckOptions,
    .positionals = BAASCliPositionalSpec{
        .name = "<file>",
        .description = "Path to workflow JSON file (mutually exclusive with --stdin)",
        .min_count = 0,
        .max_count = 1,
        .excludes_options = kCheckPositionalExcludes,
        .required_unless_excluded = true
    },
    .cli_error_exit_code = 1,
    .supports_legacy_flag = true
};

} // namespace

const BAASCliCommandSpec& baas_check_command_spec() noexcept
{
    return kCheckCommandSpec;
}

bool baas_bind_check_options(
        const BAASCliParseResult& parsed,
        BAASCheckOptions& out,
        std::string& error
)
{
    if (!parsed.ok() || parsed.command_id != "check") {
        error = "Parse result does not target the check command";
        return false;
    }
    out = {};
    out.server = parsed.string_value("--server");
    out.language = parsed.string_value("--language");
    out.error_mode = parsed.string_value("--error-mode", "all");
    out.use_stdin = parsed.flag_value("--stdin");
    if (!parsed.positionals.empty()) {
        out.workflow_file = parsed.positionals.front();
    }
    return true;
}

BAASCliParseResult baas_parse_standalone_check_args(
        const std::vector<std::string>& utf8_args,
        std::string_view program_name
) noexcept
{
    try {
        std::vector<std::string> filtered;
        filtered.reserve(utf8_args.size());
        if (!utf8_args.empty()) {
            filtered.push_back(utf8_args.front());
        } else {
            filtered.emplace_back(program_name);
        }
        bool after_dd = false;
        for (std::size_t i = 1; i < utf8_args.size(); ++i) {
            if (!after_dd && utf8_args[i] == "--") {
                after_dd = true;
                filtered.push_back(utf8_args[i]);
                continue;
            }
            if (!after_dd && utf8_args[i] == "--check") {
                continue;
            }
            filtered.push_back(utf8_args[i]);
        }
        return baas_cli_parse_for_spec(kCheckCommandSpec, filtered, 1, program_name, true);
    } catch (...) {
        BAASCliParseResult res;
        res.status = BAASCliParseStatus::ERR;
        res.command_spec = &kCheckCommandSpec;
        res.command_id = "check";
        res.exit_code = 1;
        res.error_message = "Internal CLI parse error";
        return res;
    }
}

BAAS_NAMESPACE_END
