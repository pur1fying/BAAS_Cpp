#include "cli/BAASFightCommand.h"

#include <array>

BAAS_NAMESPACE_BEGIN

namespace {

constexpr std::array<std::string_view, 1> kExcludesWorkflowFile = {
    "--workflow-file"
};

constexpr std::array<std::string_view, 1> kExcludesWorkflowName = {
    "--workflow-name"
};

constexpr std::array<std::string_view, 2> kFightCapabilities = {
    "fight.contract_a.v1",
    "fight.remote_ocr.v1"
};

constexpr std::array<BAASCliOptionSpec, 20> kFightOptions = {
    kBAASOptProjectDir,
    BAASCliOptionSpec{
        .long_name = "--run-config",
        .kind = BAASCliOptionKind::STRING,
        .group = BAASCliOptionGroupId::WORKFLOW,
        .value_name = "<path|name>",
        .default_text = "default_config",
        .description = "Path to JSON run config or config directory name"
    },
    BAASCliOptionSpec{
        .long_name = "--workflow-name",
        .kind = BAASCliOptionKind::STRING,
        .group = BAASCliOptionGroupId::WORKFLOW,
        .value_name = "<name>",
        .description = "Workflow name under resource/auto_fight_workflow",
        .excludes = kExcludesWorkflowFile
    },
    BAASCliOptionSpec{
        .long_name = "--workflow-file",
        .kind = BAASCliOptionKind::STRING,
        .group = BAASCliOptionGroupId::WORKFLOW,
        .value_name = "<path>",
        .description = "Explicit path to auto-fight workflow JSON file",
        .excludes = kExcludesWorkflowName
    },
    BAASCliOptionSpec{
        .long_name = "--workflow-id",
        .kind = BAASCliOptionKind::STRING,
        .group = BAASCliOptionGroupId::WORKFLOW,
        .value_name = "<id>",
        .description = "Workflow identifier stamped in Contract A events"
    },
    BAASCliOptionSpec{
        .long_name = "--run-id",
        .kind = BAASCliOptionKind::STRING,
        .group = BAASCliOptionGroupId::WORKFLOW,
        .value_name = "<id>",
        .description = "Run identifier stamped in Contract A events"
    },
    BAASCliOptionSpec{
        .long_name = "--event-stream",
        .kind = BAASCliOptionKind::STRING,
        .group = BAASCliOptionGroupId::WORKFLOW,
        .value_name = "<target>",
        .description = "Emit Contract A NDJSON to 'stdout' or a file path"
    },
    BAASCliOptionSpec{
        .long_name = "--skip-enter-fight",
        .kind = BAASCliOptionKind::FLAG,
        .group = BAASCliOptionGroupId::WORKFLOW,
        .description = "Wait for fight HUD directly without formation navigation"
    },
    kBAASOptOcrServer,
    kBAASOptRuntimeFile,
    kBAASOptParentPid,
    kBAASOptLogMode,
    kBAASOptLogFormat,
    kBAASOptLogDir,
    kBAASOptLogLevel,
    kBAASOptControlInHandle,
    kBAASOptControlOutHandle,
    kBAASOptControlInFd,
    kBAASOptControlOutFd,
    kBAASOptControlMode
};

constexpr BAASCliCommandSpec kFightCommandSpec = {
    .id = "fight",
    .name = "fight",
    .full_path = "fight",
    .summary = "Connect to a device and execute one isolated auto-fight session",
    .description = "Run an isolated auto-fight session with optional remote OCR and Contract A telemetry.",
    .options = kFightOptions,
    .capabilities = kFightCapabilities,
    .validate_fn = &baas_validate_control_handle_options,
    .cli_error_exit_code = 2,
    .is_default_legacy_target = true
};

} // namespace

const BAASCliCommandSpec& baas_fight_command_spec() noexcept
{
    return kFightCommandSpec;
}

bool baas_bind_fight_options(
        const BAASCliParseResult& parsed,
        BAASFightOptions& out,
        std::string& error
)
{
    if (!parsed.ok() || parsed.command_id != "fight") {
        error = "Parse result does not target the fight command";
        return false;
    }
    out = {};
    baas_bind_project_dir_options(parsed, out.project);
    baas_bind_logging_options(parsed, out.logging);
    baas_bind_supervision_options(parsed, out.supervision);
    baas_bind_ocr_client_options(parsed, out.ocr_client);
    if (!baas_bind_control_handle_options(parsed, out.control, error)) {
        return false;
    }
    out.run_config = parsed.string_value("--run-config", "default_config");
    out.workflow_name = parsed.string_value("--workflow-name");
    out.workflow_file = parsed.string_value("--workflow-file");
    out.workflow_id = parsed.string_value("--workflow-id");
    out.run_id = parsed.string_value("--run-id");
    out.event_stream = parsed.string_value("--event-stream");
    out.skip_enter_fight = parsed.flag_value("--skip-enter-fight");
    return true;
}

BAAS_NAMESPACE_END
