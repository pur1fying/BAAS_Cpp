#ifndef BAAS_CPP_MODULE_AUTO_FIGHT_MCP_MCPSERVER_H_
#define BAAS_CPP_MODULE_AUTO_FIGHT_MCP_MCPSERVER_H_

#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "core_defines.h"
#include "module/auto_fight/authoring/DraftStore.h"
#include "module/auto_fight/authoring/FileCommitter.h"
#include "module/auto_fight/authoring/PathPolicy.h"
#include "module/auto_fight/authoring/RecoveryStore.h"

BAAS_NAMESPACE_BEGIN

struct McpCliOptions {
    std::string transport = "stdio"; // "stdio" | "http"
    std::filesystem::path workspace_dir;
    std::string host = "127.0.0.1";
    int port = 0;
    int parent_pid = 0;
    bool show_help = false;
    bool require_auth = false;
    bool no_auth = false;
};

[[nodiscard]] bool is_mcp_loopback_host(const std::string& host) noexcept;

[[nodiscard]] bool parse_mcp_cli_options(
        const std::vector<std::string>& utf8_args,
        McpCliOptions& out_options,
        std::string& out_error
);

class McpWorkspaceSession {
public:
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
    McpWorkspaceSession(
            PathPolicy policy,
            std::string baas_cpp_commit
    );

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
        const std::vector<std::string>& utf8_args,
        const std::string& baas_cpp_commit,
        bool legacy
);

BAAS_NAMESPACE_END

#endif // BAAS_CPP_MODULE_AUTO_FIGHT_MCP_MCPSERVER_H_
