#ifndef BAAS_CPP_MODULE_AUTO_FIGHT_MCP_MCPSERVER_H_
#define BAAS_CPP_MODULE_AUTO_FIGHT_MCP_MCPSERVER_H_

#include <filesystem>
#include <memory>
#include <optional>
#include <string>

#include "cli/BAASMcpCommand.h"
#include "core_defines.h"
#include "module/auto_fight/authoring/DraftStore.h"
#include "module/auto_fight/authoring/FileCommitter.h"
#include "module/auto_fight/authoring/PathPolicy.h"
#include "module/auto_fight/authoring/RecoveryStore.h"

BAAS_NAMESPACE_BEGIN

class McpWorkspaceSession {
    struct Passkey {};

public:
    McpWorkspaceSession(
            Passkey,
            PathPolicy policy,
            std::string baas_cpp_commit
    );

    static std::unique_ptr<McpWorkspaceSession> create(
            const std::filesystem::path& workspace_dir,
            const std::string& baas_cpp_commit,
            std::string& out_error
    );

    [[nodiscard]] std::optional<std::string> handle_jsonrpc_line(const std::string& raw_line);

    void enable_workspace_events();
    std::string take_workspace_event();
    [[nodiscard]] std::string status_json(const std::string& transport, const std::string& url) const;

    [[nodiscard]] const PathPolicy& path_policy() const noexcept
    {
        return path_policy_;
    }

private:
    void report_change(
            const std::string& operation,
            const std::string& relative_path,
            const std::string& hash,
            const std::string& previous_path = {}
    );

    std::string pending_event_;
    bool events_enabled_ = false;
    std::string last_tool_;
    PathPolicy path_policy_;
    RecoveryStore recovery_store_;
    DraftStore draft_store_;
    FileCommitter committer_;
    std::string baas_cpp_commit_;
};

int report_mcp_failure(const std::string& message);

int run_auto_fight_mcp_server(
        const BAASMcpOptions& opts,
        const std::string& baas_cpp_commit,
        bool legacy
);

BAAS_NAMESPACE_END

#endif // BAAS_CPP_MODULE_AUTO_FIGHT_MCP_MCPSERVER_H_
