#include "module/auto_fight/authoring/AuthoringService.h"

#include <cstdint>
#include <optional>
#include <set>
#include <utility>

#include "module/auto_fight/authoring/DomainDiff.h"
#include "module/auto_fight/authoring/EditableWorkflow.h"
#include "module/auto_fight/authoring/OperationCodec.h"
#include "module/auto_fight/workflow/AuthoringHash.h"
#include "module/auto_fight/workflow/RuleCatalog.h"
#include "module/auto_fight/workflow/SchemaService.h"
#include "module/auto_fight/workflow/WorkflowParser.h"
#include "module/auto_fight/workflow/WorkflowResources.h"

BAAS_NAMESPACE_BEGIN

namespace {

using OrderedJson = nlohmann::ordered_json;

std::string read_str_or(const OrderedJson& obj, const std::string& key, const std::string& fallback = "")
{
    const auto it = obj.find(key);
    if (it != obj.end() && it->is_string()) {
        return it->get<std::string>();
    }
    return fallback;
}

std::string read_workflow_payload(const OrderedJson& req)
{
    if (req.contains("raw_json") && req["raw_json"].is_string()) {
        return req["raw_json"].get<std::string>();
    }
    if (req.contains("workflow_json") && req["workflow_json"].is_string()) {
        return req["workflow_json"].get<std::string>();
    }
    if (req.contains("workflow") && req["workflow"].is_object()) {
        return req["workflow"].dump(2);
    }
    return {};
}

OrderedJson make_rpc_error(const std::string& code, const std::string& message)
{
    return {
        {"ok", false},
        {"error", {
            {"code", code},
            {"message", message},
        }},
    };
}

} // namespace

nlohmann::ordered_json serialize_workflow_diagnostic(const WorkflowErrors& err)
{
    return {
        {"severity", err.severity == DiagnosticSeverity::ERROR_DIAGNOSTIC ? "error" : "warning"},
        {"code", err.code},
        {"rule_id", err.rule_id},
        {"path", err.path},
        {"message", err.message},
        {"actual", err.actual.is_discarded() ? nlohmann::json(nullptr) : err.actual},
        {"expected", err.expected.is_discarded() ? nlohmann::json(nullptr) : err.expected},
        {"related_paths", err.related_paths},
        {"source_file", err.source_file},
        {"byte_offset", err.byte_offset.has_value()
                ? nlohmann::json(*err.byte_offset)
                : nlohmann::json(nullptr)},
    };
}

nlohmann::ordered_json serialize_extracted_summary(
        const WorkflowModel& model,
        const std::string& raw_json
)
{
    std::vector<std::string> students;
    std::set<std::string> seen;
    auto add_student = [&](const std::string& name) {
        if (!name.empty() && name != "stu_h_bar" && seen.insert(name).second) {
            students.push_back(name);
        }
    };

    if (model.formation.all_appeared_skills.has_value()) {
        for (const auto& s : *model.formation.all_appeared_skills) {
            add_student(s);
        }
    }
    if (model.formation.front.has_value()) {
        const auto& resources = workflow_resources();
        std::set<std::string> known_skills;
        for (const auto& [_, prof] : resources.skills) {
            for (const auto& [sname, __] : prof) {
                known_skills.insert(sname);
            }
        }
        for (const auto& s : *model.formation.front) {
            if (known_skills.empty() || known_skills.contains(s)) {
                add_student(s);
            }
        }
    }

    const nlohmann::json parsed_raw = nlohmann::json::parse(raw_json, nullptr, false);
    if (parsed_raw.is_object() && parsed_raw.contains("formation") && parsed_raw["formation"].is_object()) {
        const auto& form = parsed_raw["formation"];
        if (form.contains("back") && form["back"].is_array()) {
            for (const auto& item : form["back"]) {
                if (item.is_string()) {
                    add_student(item.get<std::string>());
                }
            }
        }
    }

    return {
        {"battle_type", model.battle_type.value_or("")},
        {"yolo_model", model.yolo.has_value() ? model.yolo->model : std::string("")},
        {"state_count", model.states.size()},
        {"action_count", model.actions.size()},
        {"condition_count", model.conditions.size()},
        {"students", std::move(students)},
    };
}

nlohmann::ordered_json serialize_workflow_outline(
        const WorkflowModel& model,
        const nlohmann::ordered_json& doc
)
{
    OrderedJson states = OrderedJson::array();
    if (doc.is_object() && doc.contains("states") && doc["states"].is_object()) {
        for (const auto& [name, sbody] : doc["states"].items()) {
            const bool has_cond_trans = sbody.is_object() && sbody.contains("transitions") &&
                    sbody["transitions"].is_array() && !sbody["transitions"].empty();
            const bool has_default = sbody.is_object() && sbody.contains("default_transition") &&
                    sbody["default_transition"].is_string();
            const bool has_fail = sbody.is_object() && sbody.contains("action_fail_transition") &&
                    sbody["action_fail_transition"].is_string();
            std::string terminal_kind = "non_terminal";
            if (!has_cond_trans && !has_default && !has_fail) {
                terminal_kind = "definite_terminal";
            } else if (!has_cond_trans && !has_default && has_fail) {
                terminal_kind = "success_terminal_with_fail_escape";
            }
            states.push_back({
                {"name", name},
                {"is_start", model.start_state.has_value() && *model.start_state == name},
                {"terminal_kind", terminal_kind},
            });
        }
    }

    OrderedJson actions = OrderedJson::array();
    if (doc.is_object() && doc.contains("actions") && doc["actions"].is_object()) {
        for (const auto& [name, abody] : doc["actions"].items()) {
            actions.push_back({
                {"name", name},
                {"step_count", abody.is_array() ? abody.size() : 0},
            });
        }
    }

    OrderedJson conditions = OrderedJson::array();
    if (doc.is_object() && doc.contains("conditions") && doc["conditions"].is_object()) {
        for (const auto& [name, cbody] : doc["conditions"].items()) {
            conditions.push_back({
                {"name", name},
                {"type", (cbody.is_object() && cbody.contains("type") && cbody["type"].is_string())
                        ? cbody["type"].get<std::string>()
                        : std::string("")},
            });
        }
    }

    return {
        {"start_state", model.start_state.value_or("")},
        {"states", std::move(states)},
        {"actions", std::move(actions)},
        {"conditions", std::move(conditions)},
    };
}

nlohmann::ordered_json serialize_batch_result(const BatchExecutionResult& res)
{
    OrderedJson errs = OrderedJson::array();
    for (const auto& e : res.errors) {
        errs.push_back(serialize_workflow_diagnostic(e));
    }
    OrderedJson warns = OrderedJson::array();
    for (const auto& w : res.warnings) {
        warns.push_back(serialize_workflow_diagnostic(w));
    }
    return {
        {"ok", true},
        {"applied", res.applied},
        {"commit_eligible", res.commit_eligible},
        {"has_errors", res.has_errors},
        {"previous_revision", res.previous_revision},
        {"revision", res.revision},
        {"raw_json", res.raw_json},
        {"sha256", res.sha256},
        {"errors", std::move(errs)},
        {"warnings", std::move(warns)},
        {"domain_diff", domain_diff_to_json(res.domain_diff)},
    };
}

std::string dispatch_authoring_json_request(
        const std::string& request_utf8,
        const std::string& baas_cpp_commit
) noexcept
{
    try {
        constexpr std::size_t kMaxRequestBytes = 16u * 1024u * 1024u;
        if (request_utf8.empty() || request_utf8.size() > kMaxRequestBytes) {
            return make_rpc_error("REQUEST_SIZE_INVALID", "Request payload must be between 1 B and 16 MiB.").dump();
        }

        OrderedJson req;
        try {
            req = OrderedJson::parse(request_utf8);
        } catch (const std::exception& e) {
            return make_rpc_error("INVALID_REQUEST_JSON", e.what()).dump();
        }
        if (!req.is_object()) {
            return make_rpc_error("INVALID_REQUEST_OBJECT", "Request root must be a JSON object.").dump();
        }

        std::string op = read_str_or(req, "op");
        if (op.empty()) {
            op = read_str_or(req, "method");
        }
        if (op.empty()) {
            op = read_str_or(req, "action");
        }
        if (op.empty()) {
            return make_rpc_error("MISSING_OPERATION", "Request requires 'op' (or 'method').").dump();
        }

        const std::string server = read_str_or(req, "server", "CN");
        const std::string language = read_str_or(req, "language", "zh-cn");

        if (op == "get_contract_info") {
            OrderedJson srv_langs = OrderedJson::object();
            for (const auto& [srv, langs] : workflow_resources().server_languages) {
                srv_langs[srv] = langs;
            }
            OrderedJson resp = {
                {"ok", true},
                {"protocol_version", AUTHORING_CONTRACT_PROTOCOL_VERSION},
                {"baas_cpp_commit", baas_cpp_commit},
                {"resource_identity", workflow_resources().identity},
                {"server_languages", std::move(srv_langs)},
                {"supported_operations", supported_operation_names()},
            };
            return resp.dump();
        }

        if (op == "parse_workflow") {
            const std::string raw_json = read_workflow_payload(req);
            const std::string mode_str = read_str_or(req, "error_mode", "all");
            const WorkflowParseOptions parse_opts{
                .EmulatorServer = server,
                .EmulatorLanguage = language,
                .error_mode = (mode_str == "first") ? WorkflowParseErrorMode::FIRST : WorkflowParseErrorMode::ALL,
            };
            const WorkflowModel model = parse_workflow(raw_json, parse_opts);
            OrderedJson errs = OrderedJson::array();
            OrderedJson warns = OrderedJson::array();
            for (const auto& d : model.Errors) {
                if (d.severity == DiagnosticSeverity::ERROR_DIAGNOSTIC) {
                    errs.push_back(serialize_workflow_diagnostic(d));
                } else {
                    warns.push_back(serialize_workflow_diagnostic(d));
                }
            }
            OrderedJson parsed_doc = OrderedJson::object();
            try {
                auto tmp = OrderedJson::parse(raw_json);
                if (tmp.is_object()) {
                    parsed_doc = std::move(tmp);
                }
            } catch (const std::exception&) {
            }

            OrderedJson resp = {
                {"ok", true},
                {"baas_cpp_commit", baas_cpp_commit},
                {"resource_identity", workflow_resources().identity},
                {"sha256", sha256_hex(raw_json)},
                {"has_errors", model.has_errors()},
                {"errors", std::move(errs)},
                {"warnings", std::move(warns)},
                {"extracted_summary", serialize_extracted_summary(model, raw_json)},
                {"outline", serialize_workflow_outline(model, parsed_doc)},
            };
            return resp.dump();
        }

        if (op == "get_contextual_schema") {
            SchemaQueryOptions query;
            query.target = read_str_or(req, "target", "workflow");
            query.server = server;
            query.language = language;
            query.workflow_json = read_workflow_payload(req);
            if (req.contains("partial_input") && req["partial_input"].is_object()) {
                query.partial_input = req["partial_input"];
            }
            OrderedJson resp = {
                {"ok", true},
                {"resource_identity", workflow_resources().identity},
                {"schema", build_contextual_schema(query)},
            };
            return resp.dump();
        }

        if (op == "apply_operations" || op == "preview_operations") {
            const std::string raw_json = read_workflow_payload(req);
            if (raw_json.empty()) {
                return make_rpc_error("MISSING_WORKFLOW", "apply_operations requires 'raw_json' or 'workflow_json'.").dump();
            }
            if (!req.contains("operations")) {
                return make_rpc_error("MISSING_OPERATIONS", "apply_operations requires 'operations' array.").dump();
            }

            const std::uint64_t initial_rev = (req.contains("revision") && req["revision"].is_number_unsigned())
                    ? req["revision"].get<std::uint64_t>()
                    : 0ULL;
            std::optional<std::uint64_t> expected_rev;
            if (req.contains("expected_revision") && req["expected_revision"].is_number_unsigned()) {
                expected_rev = req["expected_revision"].get<std::uint64_t>();
            }
            const std::string expected_sha = read_str_or(req, "expected_sha256");
            const bool preview_only = (op == "preview_operations") ||
                    (req.contains("preview_only") && req["preview_only"].is_boolean() && req["preview_only"].get<bool>());

            const WorkflowParseOptions parse_opts{
                .EmulatorServer = server,
                .EmulatorLanguage = language,
                .error_mode = WorkflowParseErrorMode::ALL,
            };
            std::vector<WorkflowErrors> init_errors;
            auto editable = EditableWorkflow::from_json_bytes(raw_json, parse_opts, initial_rev, init_errors);
            if (!editable.has_value()) {
                BatchExecutionResult syn_fail;
                syn_fail.previous_revision = initial_rev;
                syn_fail.revision = initial_rev;
                syn_fail.raw_json = raw_json;
                syn_fail.sha256 = sha256_hex(raw_json);
                syn_fail.errors = std::move(init_errors);
                return serialize_batch_result(syn_fail).dump();
            }

            OperationBatch batch;
            std::vector<WorkflowErrors> decode_errors;
            if (!decode_operation_batch(req["operations"], batch, decode_errors)) {
                BatchExecutionResult dec_fail;
                dec_fail.previous_revision = editable->revision();
                dec_fail.revision = editable->revision();
                dec_fail.raw_json = editable->raw_json();
                dec_fail.sha256 = editable->sha256();
                dec_fail.errors = std::move(decode_errors);
                return serialize_batch_result(dec_fail).dump();
            }

            const BatchExecutionResult exec_res = execute_operation_batch(
                    *editable, batch, preview_only, expected_rev, expected_sha);
            return serialize_batch_result(exec_res).dump();
        }

        if (op == "diff_workflow") {
            const std::string before_raw = read_str_or(req, "before_json");
            const std::string after_raw = read_str_or(req, "after_json");
            OrderedJson before_doc;
            OrderedJson after_doc;
            try {
                before_doc = OrderedJson::parse(before_raw);
                after_doc = OrderedJson::parse(after_raw);
            } catch (const std::exception& e) {
                return make_rpc_error("INVALID_WORKFLOW_JSON", e.what()).dump();
            }
            if (!before_doc.is_object() || !after_doc.is_object()) {
                return make_rpc_error("OBJECT_KIND", "Both before_json and after_json must be JSON objects.").dump();
            }
            const auto diff = compute_domain_diff(before_doc, after_doc);
            OrderedJson resp = {
                {"ok", true},
                {"has_errors", false},
                {"errors", OrderedJson::array()},
                {"domain_diff", domain_diff_to_json(diff)},
            };
            return resp.dump();
        }

        if (op == "list_rules") {
            OrderedJson arr = OrderedJson::array();
            for (const auto& rule : list_workflow_rules()) {
                arr.push_back(workflow_rule_to_json(rule));
            }
            return OrderedJson{{"ok", true}, {"rules", std::move(arr)}}.dump();
        }

        if (op == "describe_rule") {
            const std::string rule_id = read_str_or(req, "rule_id");
            const auto* rule = find_workflow_rule(rule_id);
            if (rule == nullptr) {
                return make_rpc_error("RULE_NOT_FOUND", "Unknown rule_id: " + rule_id).dump();
            }
            return OrderedJson{{"ok", true}, {"rule", workflow_rule_to_json(*rule)}}.dump();
        }

        if (op == "analyze_compatibility") {
            const std::string raw_json = read_workflow_payload(req);
            const std::string expected_res_id = read_str_or(req, "expected_resource_identity");
            const WorkflowParseOptions parse_opts{
                .EmulatorServer = server,
                .EmulatorLanguage = language,
                .error_mode = WorkflowParseErrorMode::ALL,
            };
            const WorkflowModel model = parse_workflow(raw_json, parse_opts);
            OrderedJson errs = OrderedJson::array();
            for (const auto& d : model.Errors) {
                if (d.severity == DiagnosticSeverity::ERROR_DIAGNOSTIC) {
                    errs.push_back(serialize_workflow_diagnostic(d));
                }
            }
            const std::string actual_res_id = workflow_resources().identity;
            const bool identity_matches = expected_res_id.empty() || (expected_res_id == actual_res_id);
            OrderedJson resp = {
                {"ok", true},
                {"compatible", !model.has_errors() && identity_matches},
                {"resource_identity_matches", identity_matches},
                {"current_resource_identity", actual_res_id},
                {"expected_resource_identity", expected_res_id},
                {"baas_cpp_commit", baas_cpp_commit},
                {"has_errors", model.has_errors()},
                {"errors", std::move(errs)},
            };
            return resp.dump();
        }

        return make_rpc_error("UNKNOWN_OPERATION", "Unsupported operation: " + op).dump();
    } catch (const std::exception& e) {
        return make_rpc_error("INTERNAL_ERROR", e.what()).dump();
    } catch (...) {
        return make_rpc_error("INTERNAL_ERROR", "Unhandled unknown exception in authoring dispatcher.").dump();
    }
}

BAAS_NAMESPACE_END
