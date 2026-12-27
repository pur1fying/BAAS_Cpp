#ifndef BAAS_CPP_APPS_BAAS_CLI_BAASMCPCOMMAND_H_
#define BAAS_CPP_APPS_BAAS_CLI_BAASMCPCOMMAND_H_

#include <string>
#include <string_view>

#include "cli/BAASCliCore.h"
#include "core_defines.h"

BAAS_NAMESPACE_BEGIN

struct BAASMcpOptions {
    BAASLoggingOptions logging;
    BAASSupervisionOptions supervision;
    BAASControlHandleOptions control;
    std::string workspace;
    std::string transport = "stdio";
    std::string host = "127.0.0.1";
    int port = 0;
    bool require_auth = false;
    bool no_auth = false;
};

[[nodiscard]] bool baas_is_mcp_loopback_host(std::string_view host) noexcept;

[[nodiscard]] const BAASCliCommandSpec& baas_mcp_command_spec() noexcept;

[[nodiscard]] bool baas_bind_mcp_options(
        const BAASCliParseResult& parsed,
        BAASMcpOptions& out,
        std::string& error
);

BAAS_NAMESPACE_END

#endif // BAAS_CPP_APPS_BAAS_CLI_BAASMCPCOMMAND_H_
