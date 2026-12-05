#include "module/auto_fight/authoring/EditableWorkflow.h"

#include <algorithm>
#include <utility>

#include "module/auto_fight/workflow/AuthoringHash.h"
#include "module/auto_fight/workflow/Definition.h"

BAAS_NAMESPACE_BEGIN

namespace {

using OrderedJson = nlohmann::ordered_json;

std::string escape_json_pointer_token(const std::string& token)
{
    std::string out;
    out.reserve(token.size());
    for (const char ch : token) {
        if (ch == '~') {
            out += "~0";
        } else if (ch == '/') {
            out += "~1";
        } else {
            out.push_back(ch);
        }
    }
    return out;
}

WorkflowErrors make_domain_error(
        const std::string& code,
        const std::string& path,
        const std::string& message,
        std::vector<std::string> related = {}
)
{
    WorkflowErrors err;
    err.severity = DiagnosticSeverity::ERROR_DIAGNOSTIC;
    err.code = code;
    err.rule_id = "authoring.operation";
    err.path = path;
    err.message = message;
    err.related_paths = std::move(related);
    return err;
}

OrderedJson& ensure_object_section(OrderedJson& doc, const std::string& key)
{
    if (!doc.contains(key) || !doc[key].is_object()) {
        doc[key] = OrderedJson::object();
    }
    return doc[key];
}

void rename_ordered_member(OrderedJson& obj, const std::string& old_key, const std::string& new_key)
{
    OrderedJson rebuilt = OrderedJson::object();
    for (auto& [k, v] : obj.items()) {
        if (k == old_key) {
            rebuilt[new_key] = std::move(v);
        } else {
            rebuilt[k] = std::move(v);
        }
    }
    obj = std::move(rebuilt);
}

bool move_array_element(
        OrderedJson& arr,
        std::size_t from_index,
        std::size_t to_index,
        const std::string& path,
        WorkflowErrors& out_error
)
{
    if (!arr.is_array() || from_index >= arr.size() || to_index >= arr.size()) {
        out_error = make_domain_error("INDEX_OUT_OF_RANGE", path, "Array move index is out of range.");
        return false;
    }
    if (from_index == to_index) {
        return true;
    }
    OrderedJson moved = std::move(arr[from_index]);
    arr.erase(arr.begin() + static_cast<std::ptrdiff_t>(from_index));
    arr.insert(arr.begin() + static_cast<std::ptrdiff_t>(to_index), std::move(moved));
    return true;
}

} // namespace

std::optional<EditableWorkflow> EditableWorkflow::from_json_bytes(
        const std::string& raw_json,
        const WorkflowParseOptions& options,
        std::uint64_t initial_revision,
        std::vector<WorkflowErrors>& out_errors
)
{
    out_errors.clear();
    OrderedJson doc;
    try {
        doc = OrderedJson::parse(raw_json);
    } catch (const nlohmann::json::parse_error& e) {
        WorkflowErrors err;
        err.severity = DiagnosticSeverity::ERROR_DIAGNOSTIC;
        err.code = "JSON_PARSE_ERROR";
        err.rule_id = "workflow.json";
        err.path = "";
        err.message = e.what();
        err.byte_offset = e.byte;
        out_errors.push_back(std::move(err));
        return std::nullopt;
    }

    if (!doc.is_object()) {
        WorkflowErrors err;
        err.severity = DiagnosticSeverity::ERROR_DIAGNOSTIC;
        err.code = "OBJECT_KIND";
        err.rule_id = "workflow.json";
        err.path = "";
        err.message = "Workflow root must be a JSON object.";
        out_errors.push_back(std::move(err));
        return std::nullopt;
    }

    WorkflowParseOptions full_opts = options;
    full_opts.error_mode = WorkflowParseErrorMode::ALL;
    WorkflowModel parsed = parse_workflow(raw_json, full_opts);
    out_errors = parsed.Errors;

    EditableWorkflow wf;
    wf.document_ = std::move(doc);
    wf.raw_json_ = raw_json;
    wf.sha256_ = sha256_hex(wf.raw_json_);
    wf.revision_ = initial_revision;
    wf.parse_options_ = full_opts;
    wf.model_ = std::move(parsed);
    return wf;
}

EditableWorkflow EditableWorkflow::create_minimal(
        const std::string& start_state_name,
        const WorkflowParseOptions& options
)
{
    const std::string initial_state = start_state_name.empty() ? std::string("start") : start_state_name;
    OrderedJson doc = {
        {"battle_type", "normal"},
        {"formation", {
            {"front", OrderedJson::array()},
            {"all_appeared_skills", OrderedJson::array()},
        }},
        {"start_state", initial_state},
        {"actions", OrderedJson::object()},
        {"conditions", OrderedJson::object()},
        {"states", {{initial_state, OrderedJson::object()}}},
    };
    const std::string raw = doc.dump(2) + "\n";
    std::vector<WorkflowErrors> ignored;
    auto created = from_json_bytes(raw, options, 0, ignored);
    return std::move(*created);
}

std::vector<std::string> EditableWorkflow::find_state_references(
        const nlohmann::ordered_json& doc,
        const std::string& state_name
)
{
    std::vector<std::string> refs;
    if (doc.contains("start_state") && doc["start_state"].is_string() &&
        doc["start_state"].get_ref<const std::string&>() == state_name) {
        refs.push_back("/start_state");
    }
    if (doc.contains("states") && doc["states"].is_object()) {
        for (const auto& [sname, sbody] : doc["states"].items()) {
            if (!sbody.is_object()) {
                continue;
            }
            const std::string base = "/states/" + escape_json_pointer_token(sname);
            if (sbody.contains("default_transition") && sbody["default_transition"].is_string() &&
                sbody["default_transition"].get_ref<const std::string&>() == state_name) {
                refs.push_back(base + "/default_transition");
            }
            if (sbody.contains("action_fail_transition") && sbody["action_fail_transition"].is_string() &&
                sbody["action_fail_transition"].get_ref<const std::string&>() == state_name) {
                refs.push_back(base + "/action_fail_transition");
            }
            if (sbody.contains("transitions") && sbody["transitions"].is_array()) {
                for (std::size_t i = 0; i < sbody["transitions"].size(); ++i) {
                    const auto& tr = sbody["transitions"][i];
                    if (tr.is_object() && tr.contains("next") && tr["next"].is_string() &&
                        tr["next"].get_ref<const std::string&>() == state_name) {
                        refs.push_back(base + "/transitions/" + std::to_string(i) + "/next");
                    }
                }
            }
        }
    }
    return refs;
}

std::vector<std::string> EditableWorkflow::find_action_references(
        const nlohmann::ordered_json& doc,
        const std::string& action_name
)
{
    std::vector<std::string> refs;
    if (doc.contains("states") && doc["states"].is_object()) {
        for (const auto& [sname, sbody] : doc["states"].items()) {
            if (sbody.is_object() && sbody.contains("action") && sbody["action"].is_string() &&
                sbody["action"].get_ref<const std::string&>() == action_name) {
                refs.push_back("/states/" + escape_json_pointer_token(sname) + "/action");
            }
        }
    }
    return refs;
}

std::vector<std::string> EditableWorkflow::find_condition_references(
        const nlohmann::ordered_json& doc,
        const std::string& condition_name
)
{
    std::vector<std::string> refs;
    if (doc.contains("states") && doc["states"].is_object()) {
        for (const auto& [sname, sbody] : doc["states"].items()) {
            if (!sbody.is_object() || !sbody.contains("transitions") || !sbody["transitions"].is_array()) {
                continue;
            }
            const std::string base = "/states/" + escape_json_pointer_token(sname);
            for (std::size_t i = 0; i < sbody["transitions"].size(); ++i) {
                const auto& tr = sbody["transitions"][i];
                if (tr.is_object() && tr.contains("condition") && tr["condition"].is_string() &&
                    tr["condition"].get_ref<const std::string&>() == condition_name) {
                    refs.push_back(base + "/transitions/" + std::to_string(i) + "/condition");
                }
            }
        }
    }
    if (doc.contains("conditions") && doc["conditions"].is_object()) {
        for (const auto& [cname, cbody] : doc["conditions"].items()) {
            if (!cbody.is_object()) {
                continue;
            }
            const std::string base = "/conditions/" + escape_json_pointer_token(cname);
            for (const std::string rel : {"and", "or"}) {
                if (cbody.contains(rel) && cbody[rel].is_array()) {
                    for (std::size_t i = 0; i < cbody[rel].size(); ++i) {
                        if (cbody[rel][i].is_string() &&
                            cbody[rel][i].get_ref<const std::string&>() == condition_name) {
                            refs.push_back(base + "/" + rel + "/" + std::to_string(i));
                        }
                    }
                }
            }
        }
    }
    return refs;
}

bool EditableWorkflow::apply_operation_to_document(
        nlohmann::ordered_json& doc,
        const AuthoringOperation& op,
        WorkflowErrors& out_error
)
{
    return std::visit([&](const auto& concrete) -> bool {
        using T = std::decay_t<decltype(concrete)>;

        if constexpr (std::is_same_v<T, SetStartStateOp>) {
            doc["start_state"] = concrete.state_name;
            return true;
        } else if constexpr (std::is_same_v<T, SetBattleTypeOp>) {
            doc["battle_type"] = concrete.battle_type;
            return true;
        } else if constexpr (std::is_same_v<T, SetFormationOp>) {
            auto& form = ensure_object_section(doc, "formation");
            if (concrete.front) form["front"] = *concrete.front;
            if (concrete.back) form["back"] = *concrete.back;
            if (concrete.slot_count) form["slot_count"] = *concrete.slot_count;
            if (concrete.all_appeared_skills) form["all_appeared_skills"] = *concrete.all_appeared_skills;
            return true;
        } else if constexpr (std::is_same_v<T, SetYoloSettingOp>) {
            auto& yolo = ensure_object_section(doc, "yolo_setting");
            if (concrete.model) yolo["model"] = *concrete.model;
            if (concrete.nms_type) yolo["nms_type"] = *concrete.nms_type;
            if (concrete.update_interval) yolo["update_interval"] = *concrete.update_interval;
            return true;
        } else if constexpr (std::is_same_v<T, ClearYoloSettingOp>) {
            doc.erase("yolo_setting");
            return true;
        } else if constexpr (std::is_same_v<T, SetBossHealthOp>) {
            doc["BossHealth"] = concrete.config;
            return true;
        } else if constexpr (std::is_same_v<T, ClearBossHealthOp>) {
            doc.erase("BossHealth");
            return true;
        } else if constexpr (std::is_same_v<T, SetBattleTimeOp>) {
            doc["BattleTime"] = concrete.config;
            return true;
        } else if constexpr (std::is_same_v<T, ClearBattleTimeOp>) {
            doc.erase("BattleTime");
            return true;
        } else if constexpr (std::is_same_v<T, CreateActionOp>) {
            auto& actions = ensure_object_section(doc, "actions");
            if (actions.contains(concrete.name)) {
                out_error = make_domain_error("DUPLICATE_ELEMENT", "/actions/" + escape_json_pointer_token(concrete.name),
                        "Action '" + concrete.name + "' already exists.");
                return false;
            }
            OrderedJson arr = OrderedJson::array();
            for (const auto& step : concrete.steps) {
                arr.push_back(step);
            }
            actions[concrete.name] = std::move(arr);
            return true;
        } else if constexpr (std::is_same_v<T, CloneActionOp>) {
            auto& actions = ensure_object_section(doc, "actions");
            if (!actions.contains(concrete.source_name)) {
                out_error = make_domain_error("ELEMENT_NOT_FOUND", "/actions/" + escape_json_pointer_token(concrete.source_name),
                        "Source action '" + concrete.source_name + "' does not exist.");
                return false;
            }
            if (actions.contains(concrete.new_name)) {
                out_error = make_domain_error("DUPLICATE_ELEMENT", "/actions/" + escape_json_pointer_token(concrete.new_name),
                        "Action '" + concrete.new_name + "' already exists.");
                return false;
            }
            actions[concrete.new_name] = actions[concrete.source_name];
            return true;
        } else if constexpr (std::is_same_v<T, RenameActionOp>) {
            auto& actions = ensure_object_section(doc, "actions");
            if (!actions.contains(concrete.old_name)) {
                out_error = make_domain_error("ELEMENT_NOT_FOUND", "/actions/" + escape_json_pointer_token(concrete.old_name),
                        "Action '" + concrete.old_name + "' does not exist.");
                return false;
            }
            if (concrete.old_name == concrete.new_name) {
                return true;
            }
            if (actions.contains(concrete.new_name)) {
                out_error = make_domain_error("DUPLICATE_ELEMENT", "/actions/" + escape_json_pointer_token(concrete.new_name),
                        "Action '" + concrete.new_name + "' already exists.");
                return false;
            }
            rename_ordered_member(actions, concrete.old_name, concrete.new_name);
            if (doc.contains("states") && doc["states"].is_object()) {
                for (auto& [_, sbody] : doc["states"].items()) {
                    if (sbody.is_object() && sbody.contains("action") && sbody["action"].is_string() &&
                        sbody["action"].get_ref<const std::string&>() == concrete.old_name) {
                        sbody["action"] = concrete.new_name;
                    }
                }
            }
            return true;
        } else if constexpr (std::is_same_v<T, DeleteActionOp>) {
            auto& actions = ensure_object_section(doc, "actions");
            if (!actions.contains(concrete.name)) {
                out_error = make_domain_error("ELEMENT_NOT_FOUND", "/actions/" + escape_json_pointer_token(concrete.name),
                        "Action '" + concrete.name + "' does not exist.");
                return false;
            }
            const auto refs = find_action_references(doc, concrete.name);
            if (!refs.empty()) {
                out_error = make_domain_error("ELEMENT_REFERENCED", "/actions/" + escape_json_pointer_token(concrete.name),
                        "Cannot delete referenced action '" + concrete.name + "'.", refs);
                return false;
            }
            actions.erase(concrete.name);
            return true;
        } else if constexpr (std::is_same_v<T, InsertActionStepOp>) {
            auto& actions = ensure_object_section(doc, "actions");
            const std::string apath = "/actions/" + escape_json_pointer_token(concrete.action_name);
            if (!actions.contains(concrete.action_name) || !actions[concrete.action_name].is_array()) {
                out_error = make_domain_error("ELEMENT_NOT_FOUND", apath, "Action '" + concrete.action_name + "' does not exist.");
                return false;
            }
            auto& steps = actions[concrete.action_name];
            const std::size_t idx = concrete.index.value_or(steps.size());
            if (idx > steps.size()) {
                out_error = make_domain_error("INDEX_OUT_OF_RANGE", apath, "Insert step index out of range.");
                return false;
            }
            steps.insert(steps.begin() + static_cast<std::ptrdiff_t>(idx), concrete.step);
            return true;
        } else if constexpr (std::is_same_v<T, ReplaceActionStepOp>) {
            auto& actions = ensure_object_section(doc, "actions");
            const std::string apath = "/actions/" + escape_json_pointer_token(concrete.action_name);
            if (!actions.contains(concrete.action_name) || !actions[concrete.action_name].is_array()) {
                out_error = make_domain_error("ELEMENT_NOT_FOUND", apath, "Action '" + concrete.action_name + "' does not exist.");
                return false;
            }
            auto& steps = actions[concrete.action_name];
            if (concrete.index >= steps.size()) {
                out_error = make_domain_error("INDEX_OUT_OF_RANGE", apath + "/" + std::to_string(concrete.index), "Step index out of range.");
                return false;
            }
            steps[concrete.index] = concrete.step;
            return true;
        } else if constexpr (std::is_same_v<T, UpdateActionStepOp>) {
            auto& actions = ensure_object_section(doc, "actions");
            const std::string apath = "/actions/" + escape_json_pointer_token(concrete.action_name);
            if (!actions.contains(concrete.action_name) || !actions[concrete.action_name].is_array()) {
                out_error = make_domain_error("ELEMENT_NOT_FOUND", apath, "Action '" + concrete.action_name + "' does not exist.");
                return false;
            }
            auto& steps = actions[concrete.action_name];
            if (concrete.index >= steps.size() || !steps[concrete.index].is_object()) {
                out_error = make_domain_error("INDEX_OUT_OF_RANGE", apath + "/" + std::to_string(concrete.index), "Step index out of range.");
                return false;
            }
            auto& step_obj = steps[concrete.index];
            const std::string wire_t = (step_obj.contains("t") && step_obj["t"].is_string())
                    ? step_obj["t"].template get<std::string>()
                    : std::string{};
            for (const auto& [fk, fv] : concrete.fields.items()) {
                if (!is_owned_action_step_field(wire_t, fk)) {
                    out_error = make_domain_error("UNOWNED_FIELD",
                            apath + "/" + std::to_string(concrete.index) + "/" + fk,
                            "Field '" + fk + "' is not an editable field of '" + wire_t + "' action step.");
                    return false;
                }
                if (fv.is_null()) {
                    step_obj.erase(fk);
                } else {
                    step_obj[fk] = fv;
                }
            }
            return true;
        } else if constexpr (std::is_same_v<T, MoveActionStepOp>) {
            auto& actions = ensure_object_section(doc, "actions");
            const std::string apath = "/actions/" + escape_json_pointer_token(concrete.action_name);
            if (!actions.contains(concrete.action_name) || !actions[concrete.action_name].is_array()) {
                out_error = make_domain_error("ELEMENT_NOT_FOUND", apath, "Action '" + concrete.action_name + "' does not exist.");
                return false;
            }
            return move_array_element(actions[concrete.action_name], concrete.from_index, concrete.to_index, apath, out_error);
        } else if constexpr (std::is_same_v<T, DeleteActionStepOp>) {
            auto& actions = ensure_object_section(doc, "actions");
            const std::string apath = "/actions/" + escape_json_pointer_token(concrete.action_name);
            if (!actions.contains(concrete.action_name) || !actions[concrete.action_name].is_array()) {
                out_error = make_domain_error("ELEMENT_NOT_FOUND", apath, "Action '" + concrete.action_name + "' does not exist.");
                return false;
            }
            auto& steps = actions[concrete.action_name];
            if (concrete.index >= steps.size()) {
                out_error = make_domain_error("INDEX_OUT_OF_RANGE", apath + "/" + std::to_string(concrete.index), "Step index out of range.");
                return false;
            }
            steps.erase(steps.begin() + static_cast<std::ptrdiff_t>(concrete.index));
            return true;
        } else if constexpr (std::is_same_v<T, CreateConditionOp>) {
            auto& conditions = ensure_object_section(doc, "conditions");
            if (conditions.contains(concrete.name)) {
                out_error = make_domain_error("DUPLICATE_ELEMENT", "/conditions/" + escape_json_pointer_token(concrete.name),
                        "Condition '" + concrete.name + "' already exists.");
                return false;
            }
            conditions[concrete.name] = concrete.config;
            return true;
        } else if constexpr (std::is_same_v<T, CloneConditionOp>) {
            auto& conditions = ensure_object_section(doc, "conditions");
            if (!conditions.contains(concrete.source_name)) {
                out_error = make_domain_error("ELEMENT_NOT_FOUND", "/conditions/" + escape_json_pointer_token(concrete.source_name),
                        "Source condition '" + concrete.source_name + "' does not exist.");
                return false;
            }
            if (conditions.contains(concrete.new_name)) {
                out_error = make_domain_error("DUPLICATE_ELEMENT", "/conditions/" + escape_json_pointer_token(concrete.new_name),
                        "Condition '" + concrete.new_name + "' already exists.");
                return false;
            }
            conditions[concrete.new_name] = conditions[concrete.source_name];
            return true;
        } else if constexpr (std::is_same_v<T, RenameConditionOp>) {
            auto& conditions = ensure_object_section(doc, "conditions");
            if (!conditions.contains(concrete.old_name)) {
                out_error = make_domain_error("ELEMENT_NOT_FOUND", "/conditions/" + escape_json_pointer_token(concrete.old_name),
                        "Condition '" + concrete.old_name + "' does not exist.");
                return false;
            }
            if (concrete.old_name == concrete.new_name) {
                return true;
            }
            if (conditions.contains(concrete.new_name)) {
                out_error = make_domain_error("DUPLICATE_ELEMENT", "/conditions/" + escape_json_pointer_token(concrete.new_name),
                        "Condition '" + concrete.new_name + "' already exists.");
                return false;
            }
            rename_ordered_member(conditions, concrete.old_name, concrete.new_name);
            if (doc.contains("states") && doc["states"].is_object()) {
                for (auto& [_, sbody] : doc["states"].items()) {
                    if (sbody.is_object() && sbody.contains("transitions") && sbody["transitions"].is_array()) {
                        for (auto& tr : sbody["transitions"]) {
                            if (tr.is_object() && tr.contains("condition") && tr["condition"].is_string() &&
                                tr["condition"].get_ref<const std::string&>() == concrete.old_name) {
                                tr["condition"] = concrete.new_name;
                            }
                        }
                    }
                }
            }
            for (auto& [_, cbody] : conditions.items()) {
                if (!cbody.is_object()) {
                    continue;
                }
                for (const std::string rel : {"and", "or"}) {
                    if (cbody.contains(rel) && cbody[rel].is_array()) {
                        for (auto& child : cbody[rel]) {
                            if (child.is_string() && child.get_ref<const std::string&>() == concrete.old_name) {
                                child = concrete.new_name;
                            }
                        }
                    }
                }
            }
            return true;
        } else if constexpr (std::is_same_v<T, ReplaceConditionOp>) {
            auto& conditions = ensure_object_section(doc, "conditions");
            if (!conditions.contains(concrete.name)) {
                out_error = make_domain_error("ELEMENT_NOT_FOUND", "/conditions/" + escape_json_pointer_token(concrete.name),
                        "Condition '" + concrete.name + "' does not exist.");
                return false;
            }
            conditions[concrete.name] = concrete.config;
            return true;
        } else if constexpr (std::is_same_v<T, UpdateConditionOp>) {
            auto& conditions = ensure_object_section(doc, "conditions");
            const std::string cpath = "/conditions/" + escape_json_pointer_token(concrete.name);
            if (!conditions.contains(concrete.name) || !conditions[concrete.name].is_object()) {
                out_error = make_domain_error("ELEMENT_NOT_FOUND", cpath, "Condition '" + concrete.name + "' does not exist.");
                return false;
            }
            auto& cond_obj = conditions[concrete.name];
            const std::string wire_t = (cond_obj.contains("type") && cond_obj["type"].is_string())
                    ? cond_obj["type"].template get<std::string>()
                    : std::string{};
            for (const auto& [fk, fv] : concrete.fields.items()) {
                if (!is_owned_condition_field(wire_t, fk)) {
                    out_error = make_domain_error("UNOWNED_FIELD", cpath + "/" + fk,
                            "Field '" + fk + "' is not an editable field of '" + wire_t + "' condition.");
                    return false;
                }
                if (fv.is_null()) {
                    cond_obj.erase(fk);
                } else {
                    cond_obj[fk] = fv;
                }
            }
            return true;
        } else if constexpr (std::is_same_v<T, DeleteConditionOp>) {
            auto& conditions = ensure_object_section(doc, "conditions");
            const std::string cpath = "/conditions/" + escape_json_pointer_token(concrete.name);
            if (!conditions.contains(concrete.name)) {
                out_error = make_domain_error("ELEMENT_NOT_FOUND", cpath, "Condition '" + concrete.name + "' does not exist.");
                return false;
            }
            const auto refs = find_condition_references(doc, concrete.name);
            if (!refs.empty()) {
                out_error = make_domain_error("ELEMENT_REFERENCED", cpath,
                        "Cannot delete referenced condition '" + concrete.name + "'.", refs);
                return false;
            }
            conditions.erase(concrete.name);
            return true;
        } else if constexpr (std::is_same_v<T, AddConditionDependencyOp>) {
            auto& conditions = ensure_object_section(doc, "conditions");
            const std::string cpath = "/conditions/" + escape_json_pointer_token(concrete.condition_name);
            if (!conditions.contains(concrete.condition_name) || !conditions[concrete.condition_name].is_object()) {
                out_error = make_domain_error("ELEMENT_NOT_FOUND", cpath, "Condition '" + concrete.condition_name + "' does not exist.");
                return false;
            }
            auto& cond_obj = conditions[concrete.condition_name];
            if (!cond_obj.contains(concrete.relation) || !cond_obj[concrete.relation].is_array()) {
                cond_obj[concrete.relation] = OrderedJson::array();
            }
            auto& deps = cond_obj[concrete.relation];
            const std::size_t idx = concrete.index.value_or(deps.size());
            if (idx > deps.size()) {
                out_error = make_domain_error("INDEX_OUT_OF_RANGE", cpath + "/" + concrete.relation, "Dependency index out of range.");
                return false;
            }
            deps.insert(deps.begin() + static_cast<std::ptrdiff_t>(idx), concrete.referenced_condition);
            return true;
        } else if constexpr (std::is_same_v<T, RemoveConditionDependencyOp>) {
            auto& conditions = ensure_object_section(doc, "conditions");
            const std::string cpath = "/conditions/" + escape_json_pointer_token(concrete.condition_name);
            if (!conditions.contains(concrete.condition_name) || !conditions[concrete.condition_name].is_object()) {
                out_error = make_domain_error("ELEMENT_NOT_FOUND", cpath, "Condition '" + concrete.condition_name + "' does not exist.");
                return false;
            }
            auto& cond_obj = conditions[concrete.condition_name];
            if (!cond_obj.contains(concrete.relation) || !cond_obj[concrete.relation].is_array() ||
                concrete.index >= cond_obj[concrete.relation].size()) {
                out_error = make_domain_error("INDEX_OUT_OF_RANGE", cpath + "/" + concrete.relation, "Dependency index out of range.");
                return false;
            }
            cond_obj[concrete.relation].erase(cond_obj[concrete.relation].begin() + static_cast<std::ptrdiff_t>(concrete.index));
            return true;
        } else if constexpr (std::is_same_v<T, MoveConditionDependencyOp>) {
            auto& conditions = ensure_object_section(doc, "conditions");
            const std::string cpath = "/conditions/" + escape_json_pointer_token(concrete.condition_name);
            if (!conditions.contains(concrete.condition_name) || !conditions[concrete.condition_name].is_object() ||
                !conditions[concrete.condition_name].contains(concrete.relation)) {
                out_error = make_domain_error("ELEMENT_NOT_FOUND", cpath, "Condition dependency list does not exist.");
                return false;
            }
            return move_array_element(
                    conditions[concrete.condition_name][concrete.relation],
                    concrete.from_index,
                    concrete.to_index,
                    cpath + "/" + concrete.relation,
                    out_error
            );
        } else if constexpr (std::is_same_v<T, CreateStateOp>) {
            auto& states = ensure_object_section(doc, "states");
            if (states.contains(concrete.name)) {
                out_error = make_domain_error("DUPLICATE_ELEMENT", "/states/" + escape_json_pointer_token(concrete.name),
                        "State '" + concrete.name + "' already exists.");
                return false;
            }
            OrderedJson st = OrderedJson::object();
            if (concrete.desc.has_value()) {
                st["desc"] = *concrete.desc;
            }
            states[concrete.name] = std::move(st);
            return true;
        } else if constexpr (std::is_same_v<T, CloneStateOp>) {
            auto& states = ensure_object_section(doc, "states");
            if (!states.contains(concrete.source_name)) {
                out_error = make_domain_error("ELEMENT_NOT_FOUND", "/states/" + escape_json_pointer_token(concrete.source_name),
                        "Source state '" + concrete.source_name + "' does not exist.");
                return false;
            }
            if (states.contains(concrete.new_name)) {
                out_error = make_domain_error("DUPLICATE_ELEMENT", "/states/" + escape_json_pointer_token(concrete.new_name),
                        "State '" + concrete.new_name + "' already exists.");
                return false;
            }
            states[concrete.new_name] = states[concrete.source_name];
            return true;
        } else if constexpr (std::is_same_v<T, RenameStateOp>) {
            auto& states = ensure_object_section(doc, "states");
            if (!states.contains(concrete.old_name)) {
                out_error = make_domain_error("ELEMENT_NOT_FOUND", "/states/" + escape_json_pointer_token(concrete.old_name),
                        "State '" + concrete.old_name + "' does not exist.");
                return false;
            }
            if (concrete.old_name == concrete.new_name) {
                return true;
            }
            if (states.contains(concrete.new_name)) {
                out_error = make_domain_error("DUPLICATE_ELEMENT", "/states/" + escape_json_pointer_token(concrete.new_name),
                        "State '" + concrete.new_name + "' already exists.");
                return false;
            }
            rename_ordered_member(states, concrete.old_name, concrete.new_name);
            if (doc.contains("start_state") && doc["start_state"].is_string() &&
                doc["start_state"].get_ref<const std::string&>() == concrete.old_name) {
                doc["start_state"] = concrete.new_name;
            }
            for (auto& [_, sbody] : states.items()) {
                if (!sbody.is_object()) {
                    continue;
                }
                if (sbody.contains("default_transition") && sbody["default_transition"].is_string() &&
                    sbody["default_transition"].get_ref<const std::string&>() == concrete.old_name) {
                    sbody["default_transition"] = concrete.new_name;
                }
                if (sbody.contains("action_fail_transition") && sbody["action_fail_transition"].is_string() &&
                    sbody["action_fail_transition"].get_ref<const std::string&>() == concrete.old_name) {
                    sbody["action_fail_transition"] = concrete.new_name;
                }
                if (sbody.contains("transitions") && sbody["transitions"].is_array()) {
                    for (auto& tr : sbody["transitions"]) {
                        if (tr.is_object() && tr.contains("next") && tr["next"].is_string() &&
                            tr["next"].get_ref<const std::string&>() == concrete.old_name) {
                            tr["next"] = concrete.new_name;
                        }
                    }
                }
            }
            return true;
        } else if constexpr (std::is_same_v<T, DeleteStateOp>) {
            auto& states = ensure_object_section(doc, "states");
            const std::string spath = "/states/" + escape_json_pointer_token(concrete.name);
            if (!states.contains(concrete.name)) {
                out_error = make_domain_error("ELEMENT_NOT_FOUND", spath, "State '" + concrete.name + "' does not exist.");
                return false;
            }
            const auto refs = find_state_references(doc, concrete.name);
            if (!refs.empty()) {
                out_error = make_domain_error("ELEMENT_REFERENCED", spath,
                        "Cannot delete referenced state '" + concrete.name + "'.", refs);
                return false;
            }
            states.erase(concrete.name);
            return true;
        } else if constexpr (std::is_same_v<T, SetStateDescOp>) {
            auto& states = ensure_object_section(doc, "states");
            if (!states.contains(concrete.state_name) || !states[concrete.state_name].is_object()) {
                out_error = make_domain_error("ELEMENT_NOT_FOUND", "/states/" + escape_json_pointer_token(concrete.state_name),
                        "State '" + concrete.state_name + "' does not exist.");
                return false;
            }
            states[concrete.state_name]["desc"] = concrete.desc;
            return true;
        } else if constexpr (std::is_same_v<T, ClearStateDescOp>) {
            auto& states = ensure_object_section(doc, "states");
            if (!states.contains(concrete.state_name) || !states[concrete.state_name].is_object()) {
                out_error = make_domain_error("ELEMENT_NOT_FOUND", "/states/" + escape_json_pointer_token(concrete.state_name),
                        "State '" + concrete.state_name + "' does not exist.");
                return false;
            }
            states[concrete.state_name].erase("desc");
            return true;
        } else if constexpr (std::is_same_v<T, SetStateActionOp>) {
            auto& states = ensure_object_section(doc, "states");
            if (!states.contains(concrete.state_name) || !states[concrete.state_name].is_object()) {
                out_error = make_domain_error("ELEMENT_NOT_FOUND", "/states/" + escape_json_pointer_token(concrete.state_name),
                        "State '" + concrete.state_name + "' does not exist.");
                return false;
            }
            states[concrete.state_name]["action"] = concrete.action_name;
            return true;
        } else if constexpr (std::is_same_v<T, ClearStateActionOp>) {
            auto& states = ensure_object_section(doc, "states");
            if (!states.contains(concrete.state_name) || !states[concrete.state_name].is_object()) {
                out_error = make_domain_error("ELEMENT_NOT_FOUND", "/states/" + escape_json_pointer_token(concrete.state_name),
                        "State '" + concrete.state_name + "' does not exist.");
                return false;
            }
            states[concrete.state_name].erase("action");
            return true;
        } else if constexpr (std::is_same_v<T, SetDefaultTransitionOp>) {
            auto& states = ensure_object_section(doc, "states");
            if (!states.contains(concrete.state_name) || !states[concrete.state_name].is_object()) {
                out_error = make_domain_error("ELEMENT_NOT_FOUND", "/states/" + escape_json_pointer_token(concrete.state_name),
                        "State '" + concrete.state_name + "' does not exist.");
                return false;
            }
            states[concrete.state_name]["default_transition"] = concrete.target_state;
            return true;
        } else if constexpr (std::is_same_v<T, ClearDefaultTransitionOp>) {
            auto& states = ensure_object_section(doc, "states");
            if (!states.contains(concrete.state_name) || !states[concrete.state_name].is_object()) {
                out_error = make_domain_error("ELEMENT_NOT_FOUND", "/states/" + escape_json_pointer_token(concrete.state_name),
                        "State '" + concrete.state_name + "' does not exist.");
                return false;
            }
            states[concrete.state_name].erase("default_transition");
            return true;
        } else if constexpr (std::is_same_v<T, SetActionFailTransitionOp>) {
            auto& states = ensure_object_section(doc, "states");
            if (!states.contains(concrete.state_name) || !states[concrete.state_name].is_object()) {
                out_error = make_domain_error("ELEMENT_NOT_FOUND", "/states/" + escape_json_pointer_token(concrete.state_name),
                        "State '" + concrete.state_name + "' does not exist.");
                return false;
            }
            states[concrete.state_name]["action_fail_transition"] = concrete.target_state;
            return true;
        } else if constexpr (std::is_same_v<T, ClearActionFailTransitionOp>) {
            auto& states = ensure_object_section(doc, "states");
            if (!states.contains(concrete.state_name) || !states[concrete.state_name].is_object()) {
                out_error = make_domain_error("ELEMENT_NOT_FOUND", "/states/" + escape_json_pointer_token(concrete.state_name),
                        "State '" + concrete.state_name + "' does not exist.");
                return false;
            }
            states[concrete.state_name].erase("action_fail_transition");
            return true;
        } else if constexpr (std::is_same_v<T, InsertConditionTransitionOp>) {
            auto& states = ensure_object_section(doc, "states");
            const std::string spath = "/states/" + escape_json_pointer_token(concrete.state_name);
            if (!states.contains(concrete.state_name) || !states[concrete.state_name].is_object()) {
                out_error = make_domain_error("ELEMENT_NOT_FOUND", spath, "State '" + concrete.state_name + "' does not exist.");
                return false;
            }
            auto& st = states[concrete.state_name];
            if (!st.contains("transitions") || !st["transitions"].is_array()) {
                st["transitions"] = OrderedJson::array();
            }
            auto& trs = st["transitions"];
            const std::size_t idx = concrete.index.value_or(trs.size());
            if (idx > trs.size()) {
                out_error = make_domain_error("INDEX_OUT_OF_RANGE", spath + "/transitions", "Transition index out of range.");
                return false;
            }
            OrderedJson tr = {
                {"condition", concrete.condition_name},
                {"next", concrete.target_state},
            };
            trs.insert(trs.begin() + static_cast<std::ptrdiff_t>(idx), std::move(tr));
            return true;
        } else if constexpr (std::is_same_v<T, UpdateConditionTransitionOp>) {
            auto& states = ensure_object_section(doc, "states");
            const std::string spath = "/states/" + escape_json_pointer_token(concrete.state_name);
            if (!states.contains(concrete.state_name) || !states[concrete.state_name].is_object() ||
                !states[concrete.state_name].contains("transitions") || !states[concrete.state_name]["transitions"].is_array()) {
                out_error = make_domain_error("ELEMENT_NOT_FOUND", spath + "/transitions", "State transitions array does not exist.");
                return false;
            }
            auto& trs = states[concrete.state_name]["transitions"];
            if (concrete.index >= trs.size() || !trs[concrete.index].is_object()) {
                out_error = make_domain_error("INDEX_OUT_OF_RANGE", spath + "/transitions/" + std::to_string(concrete.index),
                        "Transition index out of range.");
                return false;
            }
            if (concrete.condition_name) {
                trs[concrete.index]["condition"] = *concrete.condition_name;
            }
            if (concrete.target_state) {
                trs[concrete.index]["next"] = *concrete.target_state;
            }
            return true;
        } else if constexpr (std::is_same_v<T, MoveConditionTransitionOp>) {
            auto& states = ensure_object_section(doc, "states");
            const std::string spath = "/states/" + escape_json_pointer_token(concrete.state_name);
            if (!states.contains(concrete.state_name) || !states[concrete.state_name].is_object() ||
                !states[concrete.state_name].contains("transitions")) {
                out_error = make_domain_error("ELEMENT_NOT_FOUND", spath + "/transitions", "State transitions array does not exist.");
                return false;
            }
            return move_array_element(
                    states[concrete.state_name]["transitions"],
                    concrete.from_index,
                    concrete.to_index,
                    spath + "/transitions",
                    out_error
            );
        } else if constexpr (std::is_same_v<T, DeleteConditionTransitionOp>) {
            auto& states = ensure_object_section(doc, "states");
            const std::string spath = "/states/" + escape_json_pointer_token(concrete.state_name);
            if (!states.contains(concrete.state_name) || !states[concrete.state_name].is_object() ||
                !states[concrete.state_name].contains("transitions") || !states[concrete.state_name]["transitions"].is_array()) {
                out_error = make_domain_error("ELEMENT_NOT_FOUND", spath + "/transitions", "State transitions array does not exist.");
                return false;
            }
            auto& trs = states[concrete.state_name]["transitions"];
            if (concrete.index >= trs.size()) {
                out_error = make_domain_error("INDEX_OUT_OF_RANGE", spath + "/transitions/" + std::to_string(concrete.index),
                        "Transition index out of range.");
                return false;
            }
            trs.erase(trs.begin() + static_cast<std::ptrdiff_t>(concrete.index));
            return true;
        }
    }, op);
}

void EditableWorkflow::commit_candidate(
        nlohmann::ordered_json next_doc,
        std::string next_raw,
        WorkflowModel next_model
)
{
    document_ = std::move(next_doc);
    raw_json_ = std::move(next_raw);
    sha256_ = sha256_hex(raw_json_);
    ++revision_;
    model_ = std::move(next_model);
}

BAAS_NAMESPACE_END
