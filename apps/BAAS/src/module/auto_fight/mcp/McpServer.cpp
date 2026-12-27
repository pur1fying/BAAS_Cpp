#include "module/auto_fight/mcp/McpServer.h"

#include <cstdint>
#include <exception>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "BAASLocalHttp.h"
#include "McpInternal.h"
#include "RuntimePaths.h"
#include "cli/HostConfigBuilders.h"
#include "host/BAASAppHost.h"
#include "host/BAASProcessControl.h"
#include "host/BAASRuntimeInstanceLock.h"
#include "module/auto_fight/authoring/AtomicFile.h"
#include "module/auto_fight/authoring/AuthoringService.h"
#include "module/auto_fight/authoring/EditableWorkflow.h"
#include "module/auto_fight/authoring/OperationCodec.h"
#include "module/auto_fight/workflow/SchemaService.h"
#include "module/auto_fight/workflow/WorkflowParser.h"
#include "module/auto_fight/workflow/WorkflowResources.h"
#include "utils/BAASTextUtil.h"

BAAS_NAMESPACE_BEGIN

namespace {

using OrderedJson = nlohmann::ordered_json;

OrderedJson jsonrpc_result(const nlohmann::json& id, OrderedJson result)
{
    return {
        {"jsonrpc", "2.0"},
        {"id", id},
        {"result", std::move(result)},
    };
}

OrderedJson jsonrpc_error(const nlohmann::json& id, int code, const std::string& message)
{
    return {
        {"jsonrpc", "2.0"},
        {"id", id},
        {"error", {
            {"code", code},
            {"message", message},
        }},
    };
}

OrderedJson wrap_tool_result(OrderedJson payload, bool is_error)
{
    const std::string text = payload.dump();
    return {
        {"content", OrderedJson::array({
            {
                {"type", "text"},
                {"text", text},
            }
        })},
        {"structuredContent", std::move(payload)},
        {"isError", is_error},
    };
}

std::string tool_reply(const nlohmann::json& id, OrderedJson payload, bool is_error)
{
    return jsonrpc_result(id, wrap_tool_result(std::move(payload), is_error)).dump();
}

std::string tool_ok(const nlohmann::json& id, OrderedJson payload)
{
    return tool_reply(id, std::move(payload), false);
}

std::string tool_error_diag(const nlohmann::json& id, const WorkflowErrors& err)
{
    return tool_reply(id, {{"ok", false}, {"error", serialize_workflow_diagnostic(err)}}, true);
}

std::string tool_error_code(
        const nlohmann::json& id,
        const std::string& code,
        const std::string& message
)
{
    return tool_reply(
            id,
            {{"ok", false}, {"error", {{"code", code}, {"message", message}}}},
            true
    );
}

std::string tool_error_applied(
        const nlohmann::json& id,
        const std::string& code,
        const std::string& message
)
{
    return tool_reply(
            id,
            {{"ok", false}, {"applied", false}, {"error", {{"code", code}, {"message", message}}}},
            true
    );
}

OrderedJson serialize_diagnostics(
        const std::vector<WorkflowErrors>& diagnostics,
        bool errors_only = false
)
{
    OrderedJson errs = OrderedJson::array();
    for (const auto& d : diagnostics) {
        if (!errors_only || d.severity == DiagnosticSeverity::ERROR_DIAGNOSTIC) {
            errs.push_back(serialize_workflow_diagnostic(d));
        }
    }
    return errs;
}

struct WorkspaceFileRead {
    bool ok = false;
    ResolvedWorkspacePath resolved;
    AtomicReadOutcome file;
    std::string error_reply;
};

WorkspaceFileRead read_workspace_workflow(
        const PathPolicy& path_policy,
        const nlohmann::json& id,
        const std::string& relative_path
)
{
    WorkspaceFileRead out;
    WorkflowErrors path_err;
    if (!path_policy.resolve_json_path(relative_path, out.resolved, path_err)) {
        out.error_reply = tool_error_diag(id, path_err);
        return out;
    }
    out.file = atomic_read_regular_file(out.resolved.target_path);
    if (!out.file.ok) {
        out.error_reply = tool_error_code(id, out.file.error_code, out.file.message);
        return out;
    }
    out.ok = true;
    return out;
}

std::string str_arg(const OrderedJson& args, const std::string& key, const std::string& def = "")
{
    const auto it = args.find(key);
    if (it != args.end() && it->is_string()) {
        return it->get<std::string>();
    }
    return def;
}

bool bool_arg(const OrderedJson& args, const std::string& key, bool def = false)
{
    const auto it = args.find(key);
    if (it != args.end() && it->is_boolean()) {
        return it->get<bool>();
    }
    return def;
}

OrderedJson build_mcp_tools_catalog()
{
    return OrderedJson::array({
        {
            {"name", "get_contract_info"},
            {"description", "Return BAAS_Cpp commit, resource_identity, workspace root, server/language profiles, and supported typed operations."},
            {"inputSchema", {{"type", "object"}, {"properties", OrderedJson::object()}}},
        },
        {
            {"name", "list_workflows"},
            {"description", "List all .json workflow files inside the configured workspace root."},
            {"inputSchema", {{"type", "object"}, {"properties", OrderedJson::object()}}},
        },
        {
            {"name", "read_workflow"},
            {"description", "Read and validate a workflow file inside the workspace root."},
            {"inputSchema", {
                {"type", "object"},
                {"required", {"relative_path"}},
                {"properties", {
                    {"relative_path", {{"type", "string"}}},
                    {"server", {{"type", "string"}}},
                    {"language", {{"type", "string"}}},
                }},
            }},
        },
        {
            {"name", "validate_workflow"},
            {"description", "Validate a workspace file or inline raw_json against BAAS_Cpp Workflow Core."},
            {"inputSchema", {
                {"type", "object"},
                {"properties", {
                    {"relative_path", {{"type", "string"}}},
                    {"raw_json", {{"type", "string"}}},
                    {"server", {{"type", "string"}}},
                    {"language", {{"type", "string"}}},
                    {"error_mode", {{"type", "string"}, {"enum", {"all", "first"}}}},
                }},
            }},
        },
        {
            {"name", "get_contextual_schema"},
            {"description", "Return contextual JSON Schema grounded in live draft/file context and embedded resources."},
            {"inputSchema", {
                {"type", "object"},
                {"properties", {
                    {"target", {{"type", "string"}}},
                    {"relative_path", {{"type", "string"}}},
                    {"draft_id", {{"type", "string"}}},
                    {"raw_json", {{"type", "string"}}},
                    {"server", {{"type", "string"}}},
                    {"language", {{"type", "string"}}},
                    {"partial_input", {{"type", "object"}}},
                }},
            }},
        },
        {
            {"name", "list_rules"},
            {"description", "List authoritative BAAS_Cpp workflow and authoring validation rules."},
            {"inputSchema", {{"type", "object"}, {"properties", OrderedJson::object()}}},
        },
        {
            {"name", "describe_rule"},
            {"description", "Describe a specific validation rule by rule_id."},
            {"inputSchema", {
                {"type", "object"},
                {"required", {"rule_id"}},
                {"properties", {{"rule_id", {{"type", "string"}}}}},
            }},
        },
        {
            {"name", "analyze_compatibility"},
            {"description", "Perform read-only compatibility analysis against server/language and resource_identity (never auto-migrates)."},
            {"inputSchema", {
                {"type", "object"},
                {"properties", {
                    {"relative_path", {{"type", "string"}}},
                    {"raw_json", {{"type", "string"}}},
                    {"server", {{"type", "string"}}},
                    {"language", {{"type", "string"}}},
                    {"expected_resource_identity", {{"type", "string"}}},
                }},
            }},
        },
        {
            {"name", "create_workflow"},
            {"description", "Create a new minimal valid workflow file in the workspace (explicit overwrite required if file exists)."},
            {"inputSchema", {
                {"type", "object"},
                {"required", {"relative_path"}},
                {"properties", {
                    {"relative_path", {{"type", "string"}}},
                    {"start_state", {{"type", "string"}}},
                    {"server", {{"type", "string"}}},
                    {"language", {{"type", "string"}}},
                    {"overwrite", {{"type", "boolean"}}},
                }},
            }},
        },
        {
            {"name", "open_draft"},
            {"description", "Open an existing workspace workflow into an atomic revision-tracked draft."},
            {"inputSchema", {
                {"type", "object"},
                {"required", {"relative_path"}},
                {"properties", {
                    {"relative_path", {{"type", "string"}}},
                    {"server", {{"type", "string"}}},
                    {"language", {{"type", "string"}}},
                }},
            }},
        },
        {
            {"name", "apply_draft_operations"},
            {"description", "Apply an atomic batch of typed domain operations to an open draft (validation failure leaves revision unchanged)."},
            {"inputSchema", {
                {"type", "object"},
                {"required", {"draft_id", "operations"}},
                {"properties", {
                    {"draft_id", {{"type", "string"}}},
                    {"operations", {{"type", "array"}}},
                    {"preview_only", {{"type", "boolean"}}},
                    {"expected_revision", {{"type", "integer"}}},
                }},
            }},
        },
        {
            {"name", "commit_draft"},
            {"description", "Atomically commit an open valid draft to disk within the workspace."},
            {"inputSchema", {
                {"type", "object"},
                {"required", {"draft_id"}},
                {"properties", {
                    {"draft_id", {{"type", "string"}}},
                    {"target_relative_path", {{"type", "string"}}},
                    {"overwrite", {{"type", "boolean"}}},
                    {"expected_source_sha256", {{"type", "string"}}},
                }},
            }},
        },
        {
            {"name", "apply_file_operations"},
            {"description", "Atomically apply typed domain operations to a workspace workflow file and save if valid."},
            {"inputSchema", {
                {"type", "object"},
                {"required", {"relative_path", "operations"}},
                {"properties", {
                    {"relative_path", {{"type", "string"}}},
                    {"operations", {{"type", "array"}}},
                    {"server", {{"type", "string"}}},
                    {"language", {{"type", "string"}}},
                    {"expected_sha256", {{"type", "string"}}},
                    {"preview_only", {{"type", "boolean"}}},
                }},
            }},
        },
        {
            {"name", "rename_workflow"},
            {"description", "Atomically rename a workflow file inside the workspace (explicit overwrite required if destination exists)."},
            {"inputSchema", {
                {"type", "object"},
                {"required", {"source_relative_path", "target_relative_path"}},
                {"properties", {
                    {"source_relative_path", {{"type", "string"}}},
                    {"target_relative_path", {{"type", "string"}}},
                    {"overwrite", {{"type", "boolean"}}},
                }},
            }},
        },
        {
            {"name", "delete_workflow"},
            {"description", "Delete an explicit workflow file inside the workspace (requires confirm_delete=true)."},
            {"inputSchema", {
                {"type", "object"},
                {"required", {"relative_path", "confirm_delete"}},
                {"properties", {
                    {"relative_path", {{"type", "string"}}},
                    {"confirm_delete", {{"type", "boolean"}}},
                    {"expected_sha256", {{"type", "string"}}},
                }},
            }},
        },
        {
            {"name", "export_workflow"},
            {"description", "Export a validated draft or workspace workflow to an explicit target_relative_path inside the workspace."},
            {"inputSchema", {
                {"type", "object"},
                {"required", {"target_relative_path"}},
                {"properties", {
                    {"draft_id", {{"type", "string"}}},
                    {"source_relative_path", {{"type", "string"}}},
                    {"target_relative_path", {{"type", "string"}}},
                    {"server", {{"type", "string"}}},
                    {"language", {{"type", "string"}}},
                    {"overwrite", {{"type", "boolean"}}},
                }},
            }},
        },
    });
}

} // namespace

McpWorkspaceSession::McpWorkspaceSession(
        Passkey,
        PathPolicy policy,
        std::string baas_cpp_commit
)
    : path_policy_(std::move(policy)),
      recovery_store_(path_policy_.canonical_root() / ".baas_authoring_recovery"),
      draft_store_(path_policy_, recovery_store_),
      committer_(draft_store_, path_policy_),
      baas_cpp_commit_(std::move(baas_cpp_commit))
{
}

std::unique_ptr<McpWorkspaceSession> McpWorkspaceSession::create(
        const std::filesystem::path& workspace_dir,
        const std::string& baas_cpp_commit,
        std::string& out_error
)
{
    auto policy = PathPolicy::from_workspace_root(workspace_dir, out_error);
    if (!policy.has_value()) {
        return nullptr;
    }
#ifndef _WIN32
    if (!BAASTextUtil::validate_utf8(policy->canonical_root().native()).ok) {
        out_error = "Workspace canonical root path is not valid UTF-8.";
        return nullptr;
    }
#endif
    return std::make_unique<McpWorkspaceSession>(
            Passkey{},
            std::move(*policy),
            baas_cpp_commit
    );
}

void McpWorkspaceSession::enable_workspace_events()
{
    events_enabled_ = true;
}

std::string McpWorkspaceSession::status_json(const std::string& transport, const std::string& url) const
{
    const OrderedJson status = {
        {"running", true}, {"transport", transport}, {"url", url},
        {"workspace", BAASTextUtil::path_to_utf8(path_policy_.canonical_root())},
        {"lease_owner_pid", BAASProcessControl::current_pid()},
        {"active_drafts", draft_store_.open_draft_count()},
        {"last_tool", last_tool_}, {"last_error", nullptr}
    };
    return OrderedJson{{"type", "mcp_status"}, {"status", status}}.dump();
}

void McpWorkspaceSession::report_change(
        const std::string& operation,
        const std::string& relative_path,
        const std::string& hash,
        const std::string& previous_path
)
{
    if (!events_enabled_) {
        return;
    }
    OrderedJson event = {
        {"type", "workspace_changed"}, {"op", operation}, {"relative_path", relative_path}, {"sha256", hash}
    };
    if (!previous_path.empty()) {
        event["source_relative_path"] = previous_path;
    }
    pending_event_ = event.dump();
}

std::string McpWorkspaceSession::take_workspace_event()
{
    return std::exchange(pending_event_, {});
}

std::optional<std::string> McpWorkspaceSession::handle_jsonrpc_line(const std::string& raw_line)
{
    OrderedJson req;
    try {
        req = OrderedJson::parse(raw_line);
    } catch (const std::exception& e) {
        return jsonrpc_error(nullptr, -32700, std::string("Parse error: ") + e.what()).dump();
    }
    if (!req.is_object()) {
        return jsonrpc_error(nullptr, -32600, "Invalid Request: root must be a JSON object.").dump();
    }

    const bool has_id = req.contains("id");
    const nlohmann::json id = has_id ? nlohmann::json(req["id"]) : nlohmann::json(nullptr);
    if (!req.contains("method") || !req["method"].is_string()) {
        if (!has_id) {
            return std::nullopt;
        }
        return jsonrpc_error(id, -32600, "Invalid Request: missing string 'method'.").dump();
    }
    const std::string method = req["method"].get<std::string>();
    const OrderedJson params = (req.contains("params") && req["params"].is_object())
            ? req["params"]
            : OrderedJson::object();

    // JSON-RPC notifications (e.g. notifications/initialized) produce no response frame.
    if (!has_id) {
        return std::nullopt;
    }

    if (method == "ping") {
        return jsonrpc_result(id, OrderedJson::object()).dump();
    }

    if (method == "initialize") {
        std::string proto_ver = str_arg(params, "protocolVersion", "2025-06-18");
        OrderedJson init_res = {
            {"protocolVersion", proto_ver},
            {"capabilities", {
                {"tools", {{"listChanged", false}}},
                {"resources", {{"subscribe", false}, {"listChanged", false}}},
            }},
            {"serverInfo", {
                {"name", "baas-auto-fight-mcp"},
                {"version", "1.0.0"},
                {"baas_cpp_commit", baas_cpp_commit_},
                {"resource_identity", workflow_resources().identity},
            }},
        };
        return jsonrpc_result(id, std::move(init_res)).dump();
    }

    if (method == "server/discover") {
        OrderedJson disc = {
            {"protocol_version", "2026-07-28"},
            {"baas_cpp_commit", baas_cpp_commit_},
            {"resource_identity", workflow_resources().identity},
            {"workspace_root", BAASTextUtil::path_to_utf8(path_policy_.canonical_root())},
            {"methods", {"initialize", "ping", "server/discover", "tools/list", "tools/call", "resources/list", "resources/read"}},
            {"tools", build_mcp_tools_catalog()},
        };
        return jsonrpc_result(id, std::move(disc)).dump();
    }

    if (method == "tools/list") {
        return jsonrpc_result(id, {{"tools", build_mcp_tools_catalog()}}).dump();
    }

    if (method == "resources/list") {
        OrderedJson res_list = OrderedJson::array();
        for (const auto& rel : path_policy_.list_workspace_json_files()) {
            res_list.push_back({
                {"uri", "baas-axis:///" + rel},
                {"name", rel},
                {"mimeType", "application/json"},
            });
        }
        return jsonrpc_result(id, {{"resources", std::move(res_list)}}).dump();
    }

    if (method == "resources/read") {
        const std::string uri = str_arg(params, "uri");
        const std::string prefix = "baas-axis:///";
        if (uri.rfind(prefix, 0) != 0) {
            return jsonrpc_error(id, -32602, "Unsupported resource URI scheme: " + uri).dump();
        }
        const std::string rel = uri.substr(prefix.size());
        ResolvedWorkspacePath resolved;
        WorkflowErrors path_err;
        if (!path_policy_.resolve_json_path(rel, resolved, path_err)) {
            return jsonrpc_error(id, -32602, path_err.code + ": " + path_err.message).dump();
        }
        const auto read_res = atomic_read_regular_file(resolved.target_path);
        if (!read_res.ok) {
            return jsonrpc_error(id, -32602, read_res.error_code + ": " + read_res.message).dump();
        }
        OrderedJson contents = OrderedJson::array({
            {
                {"uri", uri},
                {"mimeType", "application/json"},
                {"text", read_res.bytes},
            }
        });
        return jsonrpc_result(id, {{"contents", std::move(contents)}}).dump();
    }

    if (method == "tools/call") {
        const std::string tool_name = str_arg(params, "name");
        if (events_enabled_ && tool_name.size() <= 64 &&
            tool_name.find_first_not_of("abcdefghijklmnopqrstuvwxyz_") == std::string::npos) {
            last_tool_ = tool_name;
        }
        const OrderedJson args = (params.contains("arguments") && params["arguments"].is_object())
                ? params["arguments"]
                : OrderedJson::object();
        const std::string server = str_arg(args, "server", "CN");
        const std::string language = str_arg(args, "language", "zh-cn");

        if (tool_name == "get_contract_info") {
            OrderedJson info = OrderedJson::parse(dispatch_authoring_json_request(
                    OrderedJson{{"op", "get_contract_info"}}.dump(), baas_cpp_commit_));
            info["workspace_root"] = BAASTextUtil::path_to_utf8(path_policy_.canonical_root());
            return tool_ok(id, std::move(info));
        }

        if (tool_name == "list_workflows") {
            OrderedJson items = OrderedJson::array();
            for (const auto& rel : path_policy_.list_workspace_json_files()) {
                ResolvedWorkspacePath resolved;
                WorkflowErrors ignored;
                if (path_policy_.resolve_json_path(rel, resolved, ignored)) {
                    const auto rd = atomic_read_regular_file(resolved.target_path);
                    if (rd.ok) {
                        items.push_back({
                            {"relative_path", rel},
                            {"sha256", rd.sha256},
                            {"size_bytes", rd.bytes.size()},
                        });
                    }
                }
            }
            return tool_ok(id, {{"ok", true}, {"workflows", std::move(items)}});
        }

        if (tool_name == "read_workflow") {
            const auto wf_read = read_workspace_workflow(path_policy_, id, str_arg(args, "relative_path"));
            if (!wf_read.ok) {
                return wf_read.error_reply;
            }
            OrderedJson parsed = OrderedJson::parse(dispatch_authoring_json_request(
                    OrderedJson{
                        {"op", "parse_workflow"},
                        {"raw_json", wf_read.file.bytes},
                        {"server", server},
                        {"language", language},
                    }.dump(),
                    baas_cpp_commit_
            ));
            parsed["relative_path"] = wf_read.resolved.normalized_relative;
            parsed["raw_json"] = wf_read.file.bytes;
            return tool_ok(id, std::move(parsed));
        }

        if (tool_name == "validate_workflow" || tool_name == "analyze_compatibility") {
            std::string raw_json = str_arg(args, "raw_json");
            const std::string rel = str_arg(args, "relative_path");
            if (raw_json.empty() && !rel.empty()) {
                const auto wf_read = read_workspace_workflow(path_policy_, id, rel);
                if (!wf_read.ok) {
                    return wf_read.error_reply;
                }
                raw_json = wf_read.file.bytes;
            }
            OrderedJson sub_req = {
                {"op", tool_name == "validate_workflow" ? "parse_workflow" : "analyze_compatibility"},
                {"raw_json", raw_json},
                {"server", server},
                {"language", language},
                {"error_mode", str_arg(args, "error_mode", "all")},
                {"expected_resource_identity", str_arg(args, "expected_resource_identity")},
            };
            OrderedJson out = OrderedJson::parse(dispatch_authoring_json_request(sub_req.dump(), baas_cpp_commit_));
            const bool is_err = !out.value("ok", false);
            return tool_reply(id, std::move(out), is_err);
        }

        if (tool_name == "get_contextual_schema") {
            std::string raw_json = str_arg(args, "raw_json");
            const std::string draft_id = str_arg(args, "draft_id");
            const std::string rel = str_arg(args, "relative_path");
            if (raw_json.empty() && !draft_id.empty()) {
                const auto snap = draft_store_.get_draft(draft_id);
                if (!snap.has_value()) {
                    return tool_error_code(id, "DRAFT_NOT_FOUND", "Unknown draft_id");
                }
                raw_json = snap->raw_json;
            } else if (raw_json.empty() && !rel.empty()) {
                const auto wf_read = read_workspace_workflow(path_policy_, id, rel);
                if (!wf_read.ok) {
                    return wf_read.error_reply;
                }
                raw_json = wf_read.file.bytes;
            }
            SchemaQueryOptions query;
            query.target = str_arg(args, "target", "workflow");
            query.server = server;
            query.language = language;
            query.workflow_json = std::move(raw_json);
            if (args.contains("partial_input") && args["partial_input"].is_object()) {
                query.partial_input = args["partial_input"];
            }
            return tool_ok(id, {
                {"ok", true},
                {"resource_identity", workflow_resources().identity},
                {"schema", build_contextual_schema(query)},
            });
        }

        if (tool_name == "list_rules" || tool_name == "describe_rule") {
            OrderedJson sub_req = args;
            sub_req["op"] = tool_name;
            OrderedJson out = OrderedJson::parse(dispatch_authoring_json_request(sub_req.dump(), baas_cpp_commit_));
            const bool is_err = !out.value("ok", false);
            return tool_reply(id, std::move(out), is_err);
        }

        if (tool_name == "create_workflow") {
            const std::string rel = str_arg(args, "relative_path");
            const std::string start_st = str_arg(args, "start_state", "start");
            const bool overwrite = bool_arg(args, "overwrite", false);

            ResolvedWorkspacePath resolved;
            WorkflowErrors path_err;
            if (!path_policy_.resolve_json_path(rel, resolved, path_err)) {
                return tool_error_diag(id, path_err);
            }

            const WorkflowParseOptions opts{
                .EmulatorServer = server,
                .EmulatorLanguage = language,
                .error_mode = WorkflowParseErrorMode::ALL,
            };
            const EditableWorkflow wf = EditableWorkflow::create_minimal(start_st, opts);
            if (wf.model().has_errors()) {
                return tool_error_diag(id, wf.model().Errors.front());
            }

            const auto wr = atomic_write_regular_file(resolved.target_path, wf.raw_json(), overwrite);
            if (!wr.ok) {
                return tool_error_code(id, wr.error_code, wr.message);
            }
            report_change(tool_name, resolved.normalized_relative, wr.sha256);
            return tool_ok(id, {
                {"ok", true},
                {"relative_path", resolved.normalized_relative},
                {"sha256", wr.sha256},
                {"raw_json", wf.raw_json()},
            });
        }

        if (tool_name == "open_draft") {
            const std::string rel = str_arg(args, "relative_path");
            DraftSnapshot snap;
            WorkflowErrors err;
            if (!draft_store_.open_from_file(rel, server, language, snap, err)) {
                return tool_error_diag(id, err);
            }
            return tool_ok(id, {
                {"ok", true},
                {"draft_id", snap.draft_id},
                {"relative_path", snap.relative_path},
                {"revision", snap.revision},
                {"source_sha256", snap.source_sha256},
                {"draft_sha256", snap.draft_sha256},
                {"commit_eligible", snap.commit_eligible},
            });
        }

        if (tool_name == "apply_draft_operations") {
            const std::string draft_id = str_arg(args, "draft_id");
            if (!args.contains("operations")) {
                return tool_error_code(id, "MISSING_OPERATIONS", "Missing 'operations' array.");
            }
            OperationBatch batch;
            std::vector<WorkflowErrors> dec_errs;
            if (!decode_operation_batch(args["operations"], batch, dec_errs)) {
                return tool_reply(
                        id,
                        {{"ok", false}, {"applied", false}, {"errors", serialize_diagnostics(dec_errs)}},
                        true
                );
            }
            std::optional<std::uint64_t> expected_rev;
            if (args.contains("expected_revision") && args["expected_revision"].is_number_unsigned()) {
                expected_rev = args["expected_revision"].get<std::uint64_t>();
            }
            const bool preview_only = bool_arg(args, "preview_only", false);
            const auto res = draft_store_.apply_operations(draft_id, batch, preview_only, expected_rev);
            OrderedJson out = serialize_batch_result(res);
            out["draft_id"] = draft_id;
            return tool_reply(id, std::move(out), res.has_errors);
        }

        if (tool_name == "commit_draft") {
            const std::string draft_id = str_arg(args, "draft_id");
            const std::string target_rel = str_arg(args, "target_relative_path");
            const bool overwrite = bool_arg(args, "overwrite", false);
            const std::string expected_sha = str_arg(args, "expected_source_sha256");

            const auto commit_res = committer_.commit_draft(draft_id, target_rel, overwrite, expected_sha);
            if (!commit_res.committed) {
                return tool_reply(
                        id,
                        {
                            {"ok", false},
                            {"committed", false},
                            {"errors", serialize_diagnostics(commit_res.errors)},
                        },
                        true
                );
            }
            report_change(tool_name, commit_res.relative_path, commit_res.sha256);
            return tool_ok(id, {
                {"ok", true},
                {"committed", true},
                {"draft_id", draft_id},
                {"relative_path", commit_res.relative_path},
                {"sha256", commit_res.sha256},
            });
        }

        if (tool_name == "apply_file_operations") {
            const std::string expected_sha = str_arg(args, "expected_sha256");
            const bool preview_only = bool_arg(args, "preview_only", false);
            const auto wf_read = read_workspace_workflow(path_policy_, id, str_arg(args, "relative_path"));
            if (!wf_read.ok) {
                return wf_read.error_reply;
            }
            if (!expected_sha.empty() && wf_read.file.sha256 != expected_sha) {
                return tool_error_applied(id, "REVISION_CONFLICT", "File SHA-256 mismatch.");
            }
            if (!args.contains("operations")) {
                return tool_error_code(id, "MISSING_OPERATIONS", "Missing 'operations'.");
            }
            OperationBatch batch;
            std::vector<WorkflowErrors> dec_errs;
            if (!decode_operation_batch(args["operations"], batch, dec_errs)) {
                return tool_reply(
                        id,
                        {{"ok", false}, {"applied", false}, {"errors", serialize_diagnostics(dec_errs)}},
                        true
                );
            }

            const WorkflowParseOptions opts{
                .EmulatorServer = server,
                .EmulatorLanguage = language,
                .error_mode = WorkflowParseErrorMode::ALL,
            };
            std::vector<WorkflowErrors> init_errs;
            auto editable = EditableWorkflow::from_json_bytes(wf_read.file.bytes, opts, 0, init_errs);
            if (!editable.has_value()) {
                return tool_reply(
                        id,
                        {{"ok", false}, {"applied", false}, {"errors", serialize_diagnostics(init_errs)}},
                        true
                );
            }

            const auto exec_res = execute_operation_batch(*editable, batch, preview_only);
            if (exec_res.has_errors) {
                return tool_reply(id, serialize_batch_result(exec_res), true);
            }
            if (!preview_only) {
                const auto wr = atomic_write_regular_file(
                        wf_read.resolved.target_path,
                        exec_res.raw_json,
                        true,
                        wf_read.file.sha256
                );
                if (!wr.ok) {
                    return tool_error_applied(id, wr.error_code, wr.message);
                }
                report_change(tool_name, wf_read.resolved.normalized_relative, wr.sha256);
            }
            OrderedJson out = serialize_batch_result(exec_res);
            out["relative_path"] = wf_read.resolved.normalized_relative;
            return tool_ok(id, std::move(out));
        }

        if (tool_name == "rename_workflow") {
            const std::string src_rel = str_arg(args, "source_relative_path");
            const std::string dst_rel = str_arg(args, "target_relative_path");
            const bool overwrite = bool_arg(args, "overwrite", false);
            ResolvedWorkspacePath src_res;
            ResolvedWorkspacePath dst_res;
            WorkflowErrors path_err;
            if (!path_policy_.resolve_json_path(src_rel, src_res, path_err) ||
                !path_policy_.resolve_json_path(dst_rel, dst_res, path_err)) {
                return tool_error_diag(id, path_err);
            }
            const auto rn = atomic_rename_regular_file(src_res.target_path, dst_res.target_path, overwrite);
            if (!rn.ok) {
                return tool_error_code(id, rn.error_code, rn.message);
            }
            report_change(tool_name, dst_res.normalized_relative, rn.sha256, src_res.normalized_relative);
            return tool_ok(id, {
                {"ok", true},
                {"source_relative_path", src_res.normalized_relative},
                {"target_relative_path", dst_res.normalized_relative},
                {"sha256", rn.sha256},
            });
        }

        if (tool_name == "delete_workflow") {
            const std::string rel = str_arg(args, "relative_path");
            if (!bool_arg(args, "confirm_delete", false)) {
                return tool_error_code(
                        id,
                        "CONFIRM_DELETE_REQUIRED",
                        "delete_workflow requires confirm_delete=true."
                );
            }
            ResolvedWorkspacePath resolved;
            WorkflowErrors path_err;
            if (!path_policy_.resolve_json_path(rel, resolved, path_err)) {
                return tool_error_diag(id, path_err);
            }
            const auto del = atomic_delete_regular_file(resolved.target_path, str_arg(args, "expected_sha256"));
            if (!del.ok) {
                return tool_error_code(id, del.error_code, del.message);
            }
            report_change(tool_name, resolved.normalized_relative, del.sha256);
            return tool_ok(id, {
                {"ok", true},
                {"deleted", true},
                {"relative_path", resolved.normalized_relative},
                {"deleted_sha256", del.sha256},
            });
        }

        if (tool_name == "export_workflow") {
            const std::string dst_rel = str_arg(args, "target_relative_path");
            const bool overwrite = bool_arg(args, "overwrite", false);
            ResolvedWorkspacePath dst_res;
            WorkflowErrors path_err;
            if (!path_policy_.resolve_json_path(dst_rel, dst_res, path_err)) {
                return tool_error_diag(id, path_err);
            }

            std::string raw_payload;
            const std::string draft_id = str_arg(args, "draft_id");
            const std::string src_rel = str_arg(args, "source_relative_path");
            if (!draft_id.empty()) {
                const auto snap = draft_store_.get_draft(draft_id);
                if (!snap.has_value()) {
                    return tool_error_code(id, "DRAFT_NOT_FOUND", "Unknown draft_id.");
                }
                raw_payload = snap->raw_json;
            } else if (!src_rel.empty()) {
                const auto wf_read = read_workspace_workflow(path_policy_, id, src_rel);
                if (!wf_read.ok) {
                    return wf_read.error_reply;
                }
                raw_payload = wf_read.file.bytes;
            } else {
                return tool_error_code(id, "MISSING_SOURCE", "Provide draft_id or source_relative_path.");
            }

            const WorkflowParseOptions opts{
                .EmulatorServer = server,
                .EmulatorLanguage = language,
                .error_mode = WorkflowParseErrorMode::ALL,
            };
            const WorkflowModel checked = parse_workflow(raw_payload, opts);
            if (checked.has_errors()) {
                return tool_reply(
                        id,
                        {
                            {"ok", false},
                            {"exported", false},
                            {"errors", serialize_diagnostics(checked.Errors, true)},
                        },
                        true
                );
            }

            const auto wr = atomic_write_regular_file(dst_res.target_path, raw_payload, overwrite);
            if (!wr.ok) {
                return tool_error_code(id, wr.error_code, wr.message);
            }
            report_change(tool_name, dst_res.normalized_relative, wr.sha256);
            return tool_ok(id, {
                {"ok", true},
                {"exported", true},
                {"target_relative_path", dst_res.normalized_relative},
                {"sha256", wr.sha256},
                {"resource_identity", workflow_resources().identity},
            });
        }

        return jsonrpc_error(id, -32601, "Unknown MCP tool: " + tool_name).dump();
    }

    return jsonrpc_error(id, -32601, "Method not found: " + method).dump();
}

int run_auto_fight_mcp_server(
        const BAASMcpOptions& opts,
        const std::string& baas_cpp_commit,
        bool legacy
)
{
    McpDiagnostics diagnostics;
    try {
        std::string token;
        if (opts.transport == "http") {
            token = ipc_token_from_environment();
            diagnostics.add_redact_secret(token);
            if (opts.no_auth &&
                (opts.supervision.parent_pid > 0 || opts.require_auth || !token.empty())) {
                diagnostics.try_write("Conflicting MCP authentication options");
                return 1;
            }
            if (token.empty() &&
                (opts.supervision.parent_pid > 0 || opts.require_auth || (!legacy && !opts.no_auth))) {
                diagnostics.try_write("HTTP MCP requires BAAS_IPC_TOKEN");
                return 1;
            }
        } else if (opts.no_auth || opts.require_auth) {
            diagnostics.try_write("Authentication flags require HTTP");
            return 1;
        }

        std::filesystem::path workspace_dir;
        if (!BAASTextUtil::try_utf8_to_path(opts.workspace, workspace_dir) || workspace_dir.empty()) {
            diagnostics.try_write("Invalid --workspace path");
            return 1;
        }

        std::string session_err;
        auto session = McpWorkspaceSession::create(workspace_dir, baas_cpp_commit, session_err);
        if (session == nullptr) {
            diagnostics.try_write(session_err);
            return 1;
        }

        // McpDiagnostics is the sole stderr writer in MCP mode so MCP_HTTP_LISTENING and
        // JSON diagnostics are never interleaved by BAASNonBlockingStderrSink. Only enable
        // BAASLogSystem in strict FILE_ONLY mode when file logging is requested.
        const bool enable_mcp_file_logging =
                opts.logging.log_mode == "file" ||
                opts.logging.log_mode == "stderr_and_file" ||
                (!opts.logging.log_dir.empty() && opts.logging.log_mode != "null");
        const bool suppress_diagnostics =
                opts.logging.log_mode == "file" || opts.logging.log_mode == "null";

        BAASAppHostConfig host_cfg;
        host_cfg.role = "mcp";
        host_cfg.project_dir = session->path_policy().canonical_root();
        host_cfg.init_winsock = (opts.transport == "http");
        host_cfg.enable_logging = enable_mcp_file_logging;
        if (enable_mcp_file_logging) {
            const std::filesystem::path fallback_log_root = RuntimePaths::resolve_project_dir({});
            BAASLoggingOptions file_log_opts = opts.logging;
            file_log_opts.log_mode = "file";
            host_cfg.log_config = baas_make_log_config(
                    file_log_opts,
                    fallback_log_root,
                    "mcp",
                    {},
                    token.empty() ? std::vector<std::string>{} : std::vector<std::string>{token}
            );
        }
        host_cfg.enable_crash_report = true;
        host_cfg.enable_instance_lock = true;
        host_cfg.instance_lock_file = baas_runtime_lock_path(
                session->path_policy().canonical_root(),
                "mcp"
        );
        host_cfg.instance_lock_options = BAASRuntimeLockOptions{
            .expected_role = "mcp",
            .expected_event = "ready"
        };
        host_cfg.enable_process_control = true;
        host_cfg.process_control_config.parent_pid = opts.supervision.parent_pid;
        host_cfg.enable_control_channel =
                (opts.transport == "http") ||
                (opts.control.control_mode == "inherited_handles");
        if (host_cfg.enable_control_channel) {
            host_cfg.control_channel_config = baas_make_control_channel_config(opts.control, "mcp");
        }

        BAASAppHost host(std::move(host_cfg));

        const std::string workspace_utf8 =
                BAASTextUtil::path_to_utf8(session->path_policy().canonical_root());
        if (!legacy) {
            session->enable_workspace_events();
        }
        if (opts.transport == "stdio") {
            return run_mcp_stdio_transport(
                    *session,
                    host,
                    diagnostics,
                    workspace_utf8,
                    legacy,
                    suppress_diagnostics
            );
        }
        return run_mcp_http_transport(
                *session,
                host,
                diagnostics,
                opts,
                token,
                workspace_utf8,
                legacy,
                suppress_diagnostics
        );
    } catch (const std::exception& error) {
        diagnostics.try_write(error.what());
        return 1;
    } catch (...) {
        diagnostics.try_write("Unhandled MCP server failure");
        return 1;
    }
}

BAAS_NAMESPACE_END
