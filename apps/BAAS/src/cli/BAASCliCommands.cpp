#include "cli/BAASCliCommands.h"

#include <array>

BAAS_NAMESPACE_BEGIN

namespace {

using G = BAASCliOptionGroupId;

constexpr std::array<std::string_view, 2> kCheckErrorModes = {"all", "first"};
constexpr std::array<std::string_view, 1> kCheckPosExcl = {"--stdin"};
constexpr std::array<BAASCliOptionSpec, 4> kCheckOptions = {
    baas_opt_str("--server", G::WORKFLOW, "<CN|JP|Global>", "Target game server profile", {}, true),
    baas_opt_str("--language", G::WORKFLOW, "<lang>", "Target game language profile (zh-cn|ja-jp|en-us|zh-tw|ko-kr)", {}, true),
    baas_opt_enum("--error-mode", G::WORKFLOW, "<all|first>", "all", "Diagnostic collection mode", kCheckErrorModes),
    baas_opt_flag("--stdin", G::WORKFLOW, "Read workflow JSON bytes from stdin instead of <file>")
};

constexpr BAASCliCommandSpec kCheckCommandSpec = {
    .id = "check", .name = "check", .full_path = "check",
    .summary = "Validate an auto-fight workflow offline without device initialization",
    .description = "Parse and validate an auto-fight workflow JSON file or stdin stream against Workflow Core.",
    .usage_override = "--server <CN|JP|Global> --language <lang> [--error-mode all|first] [--stdin | <file>]",
    .options = kCheckOptions,
    .positionals = {"<file>", "Path to workflow JSON file (mutually exclusive with --stdin)", 0, 1, kCheckPosExcl, true},
    .cli_error_exit_code = 1
};

constexpr std::array<std::string_view, 1> kExclWfFile = {"--workflow-file"};
constexpr std::array<std::string_view, 1> kExclWfName = {"--workflow-name"};
constexpr std::array<std::string_view, 2> kFightCaps = {"fight.contract_a.v1", "fight.remote_ocr.v1"};
constexpr std::array<BAASCliOptionSpec, 20> kFightOptions = {
    kBAASOptProjectDir,
    baas_opt_str("--run-config", G::WORKFLOW, "<path|name>", "Path to JSON run config or config directory name", "default_config"),
    baas_opt_str("--workflow-name", G::WORKFLOW, "<name>", "Workflow name under resource/auto_fight_workflow", {}, false, kExclWfFile),
    baas_opt_str("--workflow-file", G::WORKFLOW, "<path>", "Explicit path to auto-fight workflow JSON file", {}, false, kExclWfName),
    baas_opt_str("--workflow-id", G::WORKFLOW, "<id>", "Workflow identifier stamped in Contract A events"),
    baas_opt_str("--run-id", G::WORKFLOW, "<id>", "Run identifier stamped in Contract A events"),
    baas_opt_str("--event-stream", G::WORKFLOW, "<target>", "Emit Contract A NDJSON to 'stdout' or a file path"),
    baas_opt_flag("--skip-enter-fight", G::WORKFLOW, "Wait for fight HUD directly without formation navigation"),
    kBAASOptOcrServer, kBAASOptRuntimeFile, kBAASOptParentPid,
    kBAASOptLogMode, kBAASOptLogFormat, kBAASOptLogDir, kBAASOptLogLevel,
    kBAASOptControlInHandle, kBAASOptControlOutHandle, kBAASOptControlInFd, kBAASOptControlOutFd, kBAASOptControlMode
};

constexpr BAASCliCommandSpec kFightCommandSpec = {
    .id = "fight", .name = "fight", .full_path = "fight",
    .summary = "Connect to a device and execute one isolated auto-fight session",
    .description = "Run an isolated auto-fight session with optional remote OCR and Contract A telemetry.",
    .options = kFightOptions, .capabilities = kFightCaps,
    .validate_fn = &baas_validate_control_handle_options,
    .cli_error_exit_code = 2, .is_default_legacy_target = true
};

constexpr std::array<std::string_view, 6> kOcrTestLangs = {"all", "en-us", "ja-jp", "ko-kr", "zh-cn", "zh-tw"};
constexpr std::array<std::string_view, 2> kGpuExcl = {"--server-url", "--runtime-file"};
constexpr std::array<std::string_view, 1> kNoAuthExclPid = {"--parent-pid"};
constexpr std::array<std::string_view, 6> kOcrServeCaps = {
    "ocr.serve.v1", "ocr.http.v1", "ocr.health.v1", "ocr.shm.v1", "ocr.priority.v1", "ocr.auth_token.v1"
};

bool validate_ocr_serve_parsed(const BAASCliParseResult& parsed, std::string& error)
{
    if (!baas_validate_control_handle_options(parsed, error)) {
        return false;
    }
    if (!baas_is_loopback_host(parsed.string_value("--host", "127.0.0.1"))) {
        error = "OCR requires a loopback host (127.0.0.1, localhost, ::1, or [::1])";
        return false;
    }
    return true;
}

constexpr std::array<BAASCliOptionSpec, 9> kOcrRunOptions = {
    kBAASOptJson, kBAASOptProjectDir,
    baas_opt_str("--lang", G::GENERAL, "<lang>", "OCR language model key (e.g. en-us, zh-cn)", {}, true),
    baas_opt_str("--image", G::GENERAL, "<path>", "Path to input image file", {}, true),
    baas_opt_i64("--gpu-id", G::GENERAL, "<id>", "-1", "Device GPU index (-1 for CPU)", -1, 65535, kGpuExcl),
    baas_opt_flag("--single-line", G::GENERAL, "Recognize input as a single cropped text line"),
    baas_opt_str("--candidates", G::GENERAL, "<chars>", "Optional candidate character filter set"),
    kBAASOptRuntimeFile, kBAASOptServerUrl
};

constexpr std::array<BAASCliOptionSpec, 4> kOcrTestOptions = {
    kBAASOptJson, kBAASOptProjectDir,
    baas_opt_enum("--lang", G::GENERAL, "<lang>", "all", "Language suite target to verify", kOcrTestLangs),
    baas_opt_i64("--gpu-id", G::GENERAL, "<id>", "-1", "Device GPU index (-1 for CPU)", -1, 65535)
};

constexpr std::array<BAASCliOptionSpec, 16> kOcrServeOptions = {
    kBAASOptProjectDir,
    baas_opt_str("--host", G::NETWORK, "<ip>", "Loopback bind address", "127.0.0.1"),
    baas_opt_i64("--port", G::NETWORK, "<port>", "0", "TCP bind port (0 for ephemeral port)", 0, 65535),
    baas_opt_i64("--max-queue", G::NETWORK, "<n>", "32", "Maximum queued OCR requests", 2, 64),
    baas_opt_flag("--no-auth", G::NETWORK, "Disable loopback token authentication (unmanaged local dev only)", kNoAuthExclPid),
    kBAASOptRuntimeFile, kBAASOptParentPid,
    kBAASOptLogMode, kBAASOptLogFormat, kBAASOptLogDir, kBAASOptLogLevel,
    kBAASOptControlInHandle, kBAASOptControlOutHandle, kBAASOptControlInFd, kBAASOptControlOutFd, kBAASOptControlMode
};

constexpr std::array<BAASCliCommandSpec, 3> kOcrSubcommands = {
    BAASCliCommandSpec{
        .id = "ocr.run", .name = "run", .full_path = "ocr run",
        .summary = "Run single-image OCR locally or against a running OCR server",
        .description = "Recognize text in one image using local models or a managed loopback OCR server.",
        .options = kOcrRunOptions, .cli_error_exit_code = 2
    },
    BAASCliCommandSpec{
        .id = "ocr.test", .name = "test", .full_path = "ocr test",
        .summary = "Run built-in OCR model self-check suite",
        .description = "Verify installed OCR detector and recognizer models against bundled test samples.",
        .options = kOcrTestOptions, .cli_error_exit_code = 2
    },
    BAASCliCommandSpec{
        .id = "ocr.serve", .name = "serve", .full_path = "ocr serve",
        .summary = "Start the resident loopback OCR inference server",
        .description = "Serve authenticated loopback HTTP and shared-memory OCR inference requests.",
        .options = kOcrServeOptions, .capabilities = kOcrServeCaps,
        .validate_fn = &validate_ocr_serve_parsed, .cli_error_exit_code = 2
    }
};

constexpr BAASCliCommandSpec kOcrGroupCommandSpec = {
    .id = "ocr", .name = "ocr", .full_path = "ocr",
    .summary = "OCR single-image recognition, self-check, and resident server commands",
    .description = "Manage OCR inference via subcommands: run, test, and serve.",
    .subcommands = kOcrSubcommands, .cli_error_exit_code = 2
};

constexpr std::array<std::string_view, 2> kMcpTransports = {"stdio", "http"};
constexpr std::array<std::string_view, 1> kReqAuthExcl = {"--no-auth"};
constexpr std::array<std::string_view, 2> kMcpNoAuthExcl = {"--require-auth", "--parent-pid"};
constexpr std::array<std::string_view, 1> kMcpCaps = {"mcp.v1"};

bool validate_mcp_semantics(
        std::string_view transport, std::string_view host, std::string_view control_mode,
        bool require_auth, bool no_auth, std::string& error
)
{
    if (transport == "stdio") {
        if (require_auth || no_auth) {
            error = "Authentication flags require HTTP";
            return false;
        }
        if (control_mode == "guarded_stdio") {
            error = "Control mode guarded_stdio is not supported with MCP stdio transport";
            return false;
        }
    } else if (transport == "http" && !baas_is_loopback_host(host)) {
        error = "Non-loopback --host is forbidden. Use 127.0.0.1, ::1, or localhost.";
        return false;
    }
    return true;
}

bool validate_mcp_parsed(const BAASCliParseResult& parsed, std::string& error)
{
    BAASControlHandleOptions ctrl;
    if (!baas_bind_control_handle_options(parsed, ctrl, error)) {
        return false;
    }
    return validate_mcp_semantics(
            parsed.string_value("--transport", "stdio"), parsed.string_value("--host", "127.0.0.1"),
            ctrl.control_mode, parsed.flag_value("--require-auth"), parsed.flag_value("--no-auth"), error
    );
}

constexpr std::array<BAASCliOptionSpec, 16> kMcpOptions = {
    baas_opt_str("--workspace", G::GENERAL, "<dir>", "Explicit workflow workspace root directory", {}, true),
    baas_opt_enum("--transport", G::NETWORK, "<stdio|http>", "stdio", "MCP transport mode", kMcpTransports),
    baas_opt_str("--host", G::NETWORK, "<ip>", "Loopback bind address for HTTP transport", "127.0.0.1"),
    baas_opt_i64("--port", G::NETWORK, "<port>", "0", "TCP bind port for HTTP transport (0 for ephemeral port)", 0, 65535),
    kBAASOptParentPid,
    baas_opt_flag("--require-auth", G::NETWORK, "Require BAAS_IPC_TOKEN authentication for HTTP transport", kReqAuthExcl),
    baas_opt_flag("--no-auth", G::NETWORK, "Disable authentication for unmanaged local HTTP transport", kMcpNoAuthExcl),
    kBAASOptLogMode, kBAASOptLogFormat, kBAASOptLogDir, kBAASOptLogLevel,
    kBAASOptControlInHandle, kBAASOptControlOutHandle, kBAASOptControlInFd, kBAASOptControlOutFd, kBAASOptControlMode
};

constexpr BAASCliCommandSpec kMcpCommandSpec = {
    .id = "mcp", .name = "mcp", .full_path = "mcp",
    .summary = "Start the workflow authoring MCP server inside an explicit workspace",
    .description = "Run exclusive auto-fight workflow authoring MCP server over stdio or loopback HTTP.",
    .options = kMcpOptions, .capabilities = kMcpCaps,
    .validate_fn = &validate_mcp_parsed, .cli_error_exit_code = 1
};

bool require_cmd(const BAASCliParseResult& parsed, std::string_view expected, std::string& error)
{
    if (!parsed.ok() || parsed.command_id != expected) {
        error = "Parse result does not target the " + std::string(expected) + " command";
        return false;
    }
    return true;
}

void bind_common_host_opts(
        const BAASCliParseResult& parsed,
        BAASLoggingOptions& log,
        BAASSupervisionOptions& sup
)
{
    log = {
        parsed.string_value("--log-mode", "stderr"),
        parsed.string_value("--log-format", "text"),
        parsed.string_value("--log-dir"),
        parsed.string_value("--log-level", "info"),
        parsed.has_option("--log-mode"),
        parsed.has_option("--log-format"),
        parsed.has_option("--log-level")
    };
    sup = {static_cast<int>(parsed.i64_value("--parent-pid", 0)), parsed.has_option("--parent-pid")};
}

} // namespace

bool baas_is_loopback_host(std::string_view host) noexcept
{
    return host == "127.0.0.1" || host == "localhost" || host == "::1" || host == "[::1]";
}

bool baas_is_mcp_loopback_host(std::string_view host) noexcept { return baas_is_loopback_host(host); }

const BAASCliCommandSpec& baas_check_command_spec() noexcept { return kCheckCommandSpec; }
const BAASCliCommandSpec& baas_fight_command_spec() noexcept { return kFightCommandSpec; }
const BAASCliCommandSpec& baas_ocr_group_command_spec() noexcept { return kOcrGroupCommandSpec; }
const BAASCliCommandSpec& baas_ocr_run_command_spec() noexcept { return kOcrSubcommands[0]; }
const BAASCliCommandSpec& baas_ocr_test_command_spec() noexcept { return kOcrSubcommands[1]; }
const BAASCliCommandSpec& baas_ocr_serve_command_spec() noexcept { return kOcrSubcommands[2]; }
const BAASCliCommandSpec& baas_mcp_command_spec() noexcept { return kMcpCommandSpec; }

bool baas_bind_check_options(const BAASCliParseResult& parsed, BAASCheckOptions& out, std::string& error)
{
    if (!require_cmd(parsed, "check", error)) {
        return false;
    }
    out = {
        parsed.string_value("--server"),
        parsed.string_value("--language"),
        parsed.string_value("--error-mode", "all"),
        parsed.flag_value("--stdin"),
        parsed.positionals.empty() ? std::string{} : parsed.positionals.front()
    };
    return true;
}

BAASCliParseResult baas_parse_standalone_check_args(
        const std::vector<std::string>& utf8_args,
        std::string_view program_name
) noexcept
{
    auto make_err = [](std::string msg) {
        BAASCliParseResult r;
        r.status = BAASCliParseStatus::ERR;
        r.command_id = "check";
        r.exit_code = 1;
        r.error_message = std::move(msg);
        return r;
    };
    try {
        std::size_t count = 0;
        bool has_eq = false;
        for (std::size_t i = 1; i < utf8_args.size(); ++i) {
            const std::string_view arg(utf8_args[i]);
            if (arg == "--") {
                break;
            }
            if (arg == "--check") {
                ++count;
            } else if (arg.starts_with("--check=")) {
                ++count;
                has_eq = true;
            }
        }
        if (count > 1) {
            return make_err("Exclusive mode conflict");
        }
        if (has_eq) {
            return make_err("Flag option does not accept a value: --check");
        }
        return baas_cli_parse_for_spec(kCheckCommandSpec, utf8_args, 1, program_name, true, "--check");
    } catch (...) {
        return make_err("Internal CLI parse error");
    }
}

bool baas_bind_fight_options(const BAASCliParseResult& parsed, BAASFightOptions& out, std::string& error)
{
    if (!require_cmd(parsed, "fight", error)) {
        return false;
    }
    out = {};
    out.project.project_dir = parsed.string_value("--project-dir");
    bind_common_host_opts(parsed, out.logging, out.supervision);
    out.ocr_client = {parsed.string_value("--ocr-server"), parsed.string_value("--server-url"), parsed.string_value("--runtime-file")};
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

bool baas_bind_ocr_run_options(const BAASCliParseResult& parsed, BAASOcrRunOptions& out, std::string& error)
{
    if (!require_cmd(parsed, "ocr.run", error)) {
        return false;
    }
    out = {
        {parsed.flag_value("--json")},
        {parsed.string_value("--project-dir")},
        {parsed.string_value("--ocr-server"), parsed.string_value("--server-url"), parsed.string_value("--runtime-file")},
        parsed.string_value("--lang"),
        parsed.string_value("--image"),
        parsed.string_value("--candidates"),
        static_cast<int>(parsed.i64_value("--gpu-id", -1)),
        parsed.has_option("--gpu-id"),
        parsed.flag_value("--single-line")
    };
    return true;
}

bool baas_bind_ocr_test_options(const BAASCliParseResult& parsed, BAASOcrTestOptions& out, std::string& error)
{
    if (!require_cmd(parsed, "ocr.test", error)) {
        return false;
    }
    out = {
        {parsed.flag_value("--json")},
        {parsed.string_value("--project-dir")},
        parsed.string_value("--lang", "all"),
        static_cast<int>(parsed.i64_value("--gpu-id", -1)),
        parsed.has_option("--gpu-id")
    };
    return true;
}

bool baas_bind_ocr_serve_options(const BAASCliParseResult& parsed, BAASOcrServeOptions& out, std::string& error)
{
    if (!require_cmd(parsed, "ocr.serve", error)) {
        return false;
    }
    out = {};
    out.project.project_dir = parsed.string_value("--project-dir");
    bind_common_host_opts(parsed, out.logging, out.supervision);
    if (!baas_bind_control_handle_options(parsed, out.control, error)) {
        return false;
    }
    out.host = parsed.string_value("--host", "127.0.0.1");
    if (!baas_is_loopback_host(out.host)) {
        error = "OCR requires a loopback host (127.0.0.1, localhost, ::1, or [::1])";
        return false;
    }
    if (out.host == "[::1]") {
        out.host = "::1";
    }
    out.port = static_cast<int>(parsed.i64_value("--port", 0));
    out.max_queue = static_cast<int>(parsed.i64_value("--max-queue", 32));
    out.no_auth = parsed.flag_value("--no-auth");
    out.runtime_file = parsed.string_value("--runtime-file");
    return true;
}

bool baas_bind_mcp_options(const BAASCliParseResult& parsed, BAASMcpOptions& out, std::string& error)
{
    if (!require_cmd(parsed, "mcp", error)) {
        return false;
    }
    out = {};
    bind_common_host_opts(parsed, out.logging, out.supervision);
    if (!baas_bind_control_handle_options(parsed, out.control, error)) {
        return false;
    }
    out.workspace = parsed.string_value("--workspace");
    out.transport = parsed.string_value("--transport", "stdio");
    out.host = parsed.string_value("--host", "127.0.0.1");
    out.port = static_cast<int>(parsed.i64_value("--port", 0));
    out.require_auth = parsed.flag_value("--require-auth");
    out.no_auth = parsed.flag_value("--no-auth");
    return validate_mcp_semantics(out.transport, out.host, out.control.control_mode, out.require_auth, out.no_auth, error);
}

BAAS_NAMESPACE_END
