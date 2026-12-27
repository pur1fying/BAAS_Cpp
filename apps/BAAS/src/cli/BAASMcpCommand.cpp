#include "cli/BAASMcpCommand.h"

#include <array>

BAAS_NAMESPACE_BEGIN

namespace {

constexpr std::array<std::string_view, 2> kMcpTransports = {
    "stdio",
    "http"
};

constexpr std::array<std::string_view, 1> kRequireAuthExcludes = {
    "--no-auth"
};

constexpr std::array<std::string_view, 2> kNoAuthExcludes = {
    "--require-auth",
    "--parent-pid"
};

constexpr std::array<std::string_view, 1> kMcpCapabilities = {
    "mcp.v1"
};

bool validate_mcp_parsed(
        const BAASCliParseResult& parsed,
        std::string& error
)
{
    if (!baas_validate_control_handle_options(parsed, error)) {
        return false;
    }
    const std::string transport = parsed.string_value("--transport", "stdio");
    const bool require_auth = parsed.flag_value("--require-auth");
    const bool no_auth = parsed.flag_value("--no-auth");
    if (transport == "stdio" && (require_auth || no_auth)) {
        error = "Authentication flags require HTTP";
        return false;
    }
    if (transport == "http") {
        const std::string host = parsed.string_value("--host", "127.0.0.1");
        if (!baas_is_mcp_loopback_host(host)) {
            error = "Non-loopback --host is forbidden. Use 127.0.0.1, ::1, or localhost.";
            return false;
        }
    }
    return true;
}

constexpr std::array<BAASCliOptionSpec, 16> kMcpOptions = {
    BAASCliOptionSpec{
        .long_name = "--workspace",
        .kind = BAASCliOptionKind::STRING,
        .group = BAASCliOptionGroupId::WORKFLOW,
        .value_name = "<dir>",
        .description = "Explicit workflow workspace root directory",
        .required = true
    },
    BAASCliOptionSpec{
        .long_name = "--transport",
        .kind = BAASCliOptionKind::ENUM,
        .group = BAASCliOptionGroupId::NETWORK,
        .value_name = "<stdio|http>",
        .default_text = "stdio",
        .description = "MCP transport mode",
        .allowed_values = kMcpTransports
    },
    BAASCliOptionSpec{
        .long_name = "--host",
        .kind = BAASCliOptionKind::STRING,
        .group = BAASCliOptionGroupId::NETWORK,
        .value_name = "<ip>",
        .default_text = "127.0.0.1",
        .description = "Loopback bind address for HTTP transport"
    },
    BAASCliOptionSpec{
        .long_name = "--port",
        .kind = BAASCliOptionKind::INT64,
        .group = BAASCliOptionGroupId::NETWORK,
        .value_name = "<port>",
        .default_text = "0",
        .description = "TCP bind port for HTTP transport (0 for ephemeral port)",
        .min_i64 = 0,
        .max_i64 = 65535
    },
    kBAASOptParentPid,
    BAASCliOptionSpec{
        .long_name = "--require-auth",
        .kind = BAASCliOptionKind::FLAG,
        .group = BAASCliOptionGroupId::NETWORK,
        .description = "Require BAAS_IPC_TOKEN authentication for HTTP transport",
        .excludes = kRequireAuthExcludes
    },
    BAASCliOptionSpec{
        .long_name = "--no-auth",
        .kind = BAASCliOptionKind::FLAG,
        .group = BAASCliOptionGroupId::NETWORK,
        .description = "Disable authentication for unmanaged local HTTP transport",
        .excludes = kNoAuthExcludes
    },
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

constexpr BAASCliCommandSpec kMcpCommandSpec = {
    .id = "mcp",
    .name = "mcp",
    .full_path = "mcp",
    .summary = "Start the workflow authoring MCP server inside an explicit workspace",
    .description = "Run exclusive auto-fight workflow authoring MCP server over stdio or loopback HTTP.",
    .options = kMcpOptions,
    .capabilities = kMcpCapabilities,
    .validate_fn = &validate_mcp_parsed,
    .cli_error_exit_code = 1,
    .supports_legacy_flag = true
};

} // namespace

bool baas_is_mcp_loopback_host(std::string_view host) noexcept
{
    return host == "127.0.0.1" || host == "localhost" || host == "::1" || host == "[::1]";
}

const BAASCliCommandSpec& baas_mcp_command_spec() noexcept
{
    return kMcpCommandSpec;
}

bool baas_bind_mcp_options(
        const BAASCliParseResult& parsed,
        BAASMcpOptions& out,
        std::string& error
)
{
    if (!parsed.ok() || parsed.command_id != "mcp") {
        error = "Parse result does not target the mcp command";
        return false;
    }
    if (!validate_mcp_parsed(parsed, error)) {
        return false;
    }
    out = {};
    baas_bind_logging_options(parsed, out.logging);
    baas_bind_supervision_options(parsed, out.supervision);
    if (!baas_bind_control_handle_options(parsed, out.control, error)) {
        return false;
    }
    out.workspace = parsed.string_value("--workspace");
    out.transport = parsed.string_value("--transport", "stdio");
    out.host = parsed.string_value("--host", "127.0.0.1");
    out.port = static_cast<int>(parsed.i64_value("--port", 0));
    out.require_auth = parsed.flag_value("--require-auth");
    out.no_auth = parsed.flag_value("--no-auth");
    return true;
}

BAAS_NAMESPACE_END
