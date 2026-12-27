#ifndef BAAS_CPP_MODULE_AUTO_FIGHT_MCP_MCPINTERNAL_H_
#define BAAS_CPP_MODULE_AUTO_FIGHT_MCP_MCPINTERNAL_H_

#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "cli/BAASMcpCommand.h"
#include "core_defines.h"
#include "host/BAASAppHost.h"
#include "module/auto_fight/mcp/McpServer.h"

BAAS_NAMESPACE_BEGIN

// A stalled diagnostics consumer must not prevent RPC replies or supervised shutdown.
class McpDiagnostics {
public:
    McpDiagnostics();
    ~McpDiagnostics() noexcept;

    McpDiagnostics(const McpDiagnostics&) = delete;
    McpDiagnostics& operator=(const McpDiagnostics&) = delete;

    void add_redact_secret(const std::string& secret);

    bool try_write(const std::string& message);

    // Redact secrets strictly inside JSON string values BEFORE serialization so tokens such as ":"
    // or "\"" can never corrupt JSON structure.
    bool try_write_json(const std::string& json_message);

    // Emit a workspace mutation event to the structured log and, unless suppressed, to stderr.
    void emit_workspace_event(
            const std::string& event,
            bool suppress_diagnostics
    );

private:
    struct PlatformState;

    bool write_raw_locked(const std::string& payload);
    [[nodiscard]] std::string redact_locked(const std::string& input) const;

    std::mutex writer_;
    bool disabled_ = false;
    std::vector<std::string> secrets_;
    std::unique_ptr<PlatformState> platform_;
};

// Cancelable blocking line reader for MCP stdio transport (interruptible on parent exit or signal).
class McpStdioLineReader {
public:
    explicit McpStdioLineReader(const std::shared_ptr<BAASBattleControlToken>& token);
    ~McpStdioLineReader() noexcept;

    McpStdioLineReader(const McpStdioLineReader&) = delete;
    McpStdioLineReader& operator=(const McpStdioLineReader&) = delete;

    bool next_line(std::string& line);

private:
    struct State;

    std::shared_ptr<State> state_;
    std::string buffered_;
    bool eof_ = false;
};

int run_mcp_stdio_transport(
        McpWorkspaceSession& session,
        BAASAppHost& host,
        McpDiagnostics& diagnostics,
        const std::string& workspace_utf8,
        bool legacy,
        bool suppress_diagnostics
);

int run_mcp_http_transport(
        McpWorkspaceSession& session,
        BAASAppHost& host,
        McpDiagnostics& diagnostics,
        const BAASMcpOptions& opts,
        const std::string& token,
        const std::string& workspace_utf8,
        bool legacy,
        bool suppress_diagnostics
);

BAAS_NAMESPACE_END

#endif // BAAS_CPP_MODULE_AUTO_FIGHT_MCP_MCPINTERNAL_H_
