#include "module/auto_fight/authoring/OperationCodec.h"

#include <cstdint>
#include <utility>

BAAS_NAMESPACE_BEGIN

namespace {

using OrderedJson = nlohmann::ordered_json;

WorkflowErrors make_op_error(
        const std::string& code,
        const std::string& path,
        const std::string& message
)
{
    WorkflowErrors err;
    err.severity = DiagnosticSeverity::ERROR_DIAGNOSTIC;
    err.code = code;
    err.rule_id = "authoring.operation";
    err.path = path;
    err.message = message;
    return err;
}

bool read_required_string(
        const OrderedJson& obj,
        const std::string& key,
        const std::string& base_path,
        std::string& out,
        WorkflowErrors& err
)
{
    const auto it = obj.find(key);
    if (it == obj.end()) {
        err = make_op_error("MISSING_REQUIRED_FIELD", base_path + "/" + key, "Missing required string field '" + key + "'.");
        return false;
    }
    if (!it->is_string() || it->get_ref<const std::string&>().empty()) {
        err = make_op_error("FIELD_TYPE", base_path + "/" + key, "Field '" + key + "' must be a non-empty string.");
        return false;
    }
    out = it->get<std::string>();
    return true;
}

bool read_any_string(
        const OrderedJson& obj,
        const std::string& key,
        const std::string& base_path,
        std::string& out,
        WorkflowErrors& err
)
{
    const auto it = obj.find(key);
    if (it == obj.end()) {
        err = make_op_error("MISSING_REQUIRED_FIELD", base_path + "/" + key, "Missing required string field '" + key + "'.");
        return false;
    }
    if (!it->is_string()) {
        err = make_op_error("FIELD_TYPE", base_path + "/" + key, "Field '" + key + "' must be a string.");
        return false;
    }
    out = it->get<std::string>();
    return true;
}

bool read_required_index(
        const OrderedJson& obj,
        const std::string& key,
        const std::string& base_path,
        std::size_t& out,
        WorkflowErrors& err
)
{
    const auto it = obj.find(key);
    if (it == obj.end()) {
        err = make_op_error("MISSING_REQUIRED_FIELD", base_path + "/" + key, "Missing required index field '" + key + "'.");
        return false;
    }
    if (!it->is_number_integer() || it->is_boolean()) {
        err = make_op_error("FIELD_TYPE", base_path + "/" + key, "Field '" + key + "' must be a non-negative integer.");
        return false;
    }
    const auto signed_val = it->get<std::int64_t>();
    if (signed_val < 0) {
        err = make_op_error("INDEX_OUT_OF_RANGE", base_path + "/" + key, "Field '" + key + "' must be >= 0.");
        return false;
    }
    out = static_cast<std::size_t>(signed_val);
    return true;
}

bool read_optional_index(
        const OrderedJson& obj,
        const std::string& key,
        const std::string& base_path,
        std::optional<std::size_t>& out,
        WorkflowErrors& err
)
{
    const auto it = obj.find(key);
    if (it == obj.end() || it->is_null()) {
        out.reset();
        return true;
    }
    std::size_t idx = 0;
    if (!read_required_index(obj, key, base_path, idx, err)) {
        return false;
    }
    out = idx;
    return true;
}

bool read_required_object(
        const OrderedJson& obj,
        const std::string& key,
        const std::string& base_path,
        OrderedJson& out,
        WorkflowErrors& err
)
{
    const auto it = obj.find(key);
    if (it == obj.end()) {
        err = make_op_error("MISSING_REQUIRED_FIELD", base_path + "/" + key, "Missing required object field '" + key + "'.");
        return false;
    }
    if (!it->is_object()) {
        err = make_op_error("OBJECT_KIND", base_path + "/" + key, "Field '" + key + "' must be a JSON object.");
        return false;
    }
    out = *it;
    return true;
}

bool read_string_vector(
        const OrderedJson& arr,
        const std::string& path,
        std::vector<std::string>& out,
        WorkflowErrors& err
)
{
    if (!arr.is_array()) {
        err = make_op_error("ARRAY_KIND", path, "Expected string array.");
        return false;
    }
    out.clear();
    out.reserve(arr.size());
    for (std::size_t i = 0; i < arr.size(); ++i) {
        if (!arr[i].is_string()) {
            err = make_op_error("FIELD_TYPE", path + "/" + std::to_string(i), "Array item must be a string.");
            return false;
        }
        out.push_back(arr[i].get<std::string>());
    }
    return true;
}

} // namespace

const std::vector<std::string>& supported_operation_names()
{
    static const std::vector<std::string> names = {
        "set_start_state",
        "set_battle_type",
        "set_formation",
        "set_yolo_setting",
        "clear_yolo_setting",
        "set_boss_health",
        "clear_boss_health",
        "set_battle_time",
        "clear_battle_time",
        "create_action",
        "clone_action",
        "rename_action",
        "delete_action",
        "insert_action_step",
        "replace_action_step",
        "update_action_step",
        "move_action_step",
        "delete_action_step",
        "create_condition",
        "clone_condition",
        "rename_condition",
        "replace_condition",
        "update_condition",
        "delete_condition",
        "add_condition_dependency",
        "remove_condition_dependency",
        "move_condition_dependency",
        "create_state",
        "clone_state",
        "rename_state",
        "delete_state",
        "set_state_desc",
        "clear_state_desc",
        "set_state_action",
        "clear_state_action",
        "set_default_transition",
        "clear_default_transition",
        "set_action_fail_transition",
        "clear_action_fail_transition",
        "insert_condition_transition",
        "update_condition_transition",
        "move_condition_transition",
        "delete_condition_transition",
    };
    return names;
}

std::string authoring_operation_name(const AuthoringOperation& op)
{
    return supported_operation_names().at(op.index());
}

bool decode_authoring_operation(
        const nlohmann::ordered_json& item,
        const std::string& json_path,
        AuthoringOperation& out_op,
        WorkflowErrors& out_error
)
{
    if (!item.is_object()) {
        out_error = make_op_error("OBJECT_KIND", json_path, "Each authoring operation must be a JSON object.");
        return false;
    }

    // Explicitly reject RFC 6902 JSON Patch / JSON Pointer / arbitrary path writes.
    if (item.contains("path") || item.contains("json_pointer") ||
        item.contains("json_patch") || item.contains("search_replace")) {
        out_error = make_op_error(
                "INVALID_OPERATION",
                json_path,
                "JSON Patch, JSON Pointer, and arbitrary path/text replacement mutations are forbidden."
        );
        return false;
    }

    std::string op_name;
    if (item.contains("op") && item["op"].is_string()) {
        op_name = item["op"].get<std::string>();
    } else if (item.contains("operation") && item["operation"].is_string()) {
        op_name = item["operation"].get<std::string>();
    } else {
        out_error = make_op_error("MISSING_REQUIRED_FIELD", json_path + "/op", "Operation object requires string field 'op'.");
        return false;
    }

    if (op_name == "set_start_state") {
        SetStartStateOp v;
        if (!read_required_string(item, "state_name", json_path, v.state_name, out_error)) {
            if (item.contains("state")) {
                if (!read_required_string(item, "state", json_path, v.state_name, out_error)) {
                    return false;
                }
            } else {
                return false;
            }
        }
        out_op = std::move(v);
        return true;
    }
    if (op_name == "set_battle_type") {
        SetBattleTypeOp v;
        if (!read_required_string(item, "battle_type", json_path, v.battle_type, out_error)) {
            return false;
        }
        out_op = std::move(v);
        return true;
    }
    if (op_name == "set_formation") {
        SetFormationOp v;
        if (item.contains("front")) {
            std::vector<std::string> vec;
            if (!read_string_vector(item["front"], json_path + "/front", vec, out_error)) {
                return false;
            }
            v.front = std::move(vec);
        }
        if (item.contains("back")) {
            std::vector<std::string> vec;
            if (!read_string_vector(item["back"], json_path + "/back", vec, out_error)) {
                return false;
            }
            v.back = std::move(vec);
        }
        if (item.contains("slot_count")) {
            if (!item["slot_count"].is_number_integer() || item["slot_count"].is_boolean()) {
                out_error = make_op_error("FIELD_TYPE", json_path + "/slot_count", "'slot_count' must be an integer.");
                return false;
            }
            v.slot_count = item["slot_count"].get<std::int32_t>();
        }
        if (item.contains("all_appeared_skills")) {
            std::vector<std::string> vec;
            if (!read_string_vector(item["all_appeared_skills"], json_path + "/all_appeared_skills", vec, out_error)) {
                return false;
            }
            v.all_appeared_skills = std::move(vec);
        }
        out_op = std::move(v);
        return true;
    }
    if (op_name == "set_yolo_setting") {
        SetYoloSettingOp v;
        if (item.contains("model")) {
            std::string m;
            if (!read_required_string(item, "model", json_path, m, out_error)) {
                return false;
            }
            v.model = std::move(m);
        }
        if (item.contains("nms_type")) {
            std::string nms;
            if (!read_required_string(item, "nms_type", json_path, nms, out_error)) {
                return false;
            }
            v.nms_type = std::move(nms);
        }
        if (item.contains("update_interval")) {
            if (!item["update_interval"].is_number_integer() || item["update_interval"].is_boolean()) {
                out_error = make_op_error("FIELD_TYPE", json_path + "/update_interval", "'update_interval' must be an integer.");
                return false;
            }
            v.update_interval = item["update_interval"].get<std::int64_t>();
        }
        out_op = std::move(v);
        return true;
    }
    if (op_name == "clear_yolo_setting") {
        out_op = ClearYoloSettingOp{};
        return true;
    }
    if (op_name == "set_boss_health") {
        SetBossHealthOp v;
        if (!read_required_object(item, "config", json_path, v.config, out_error)) {
            return false;
        }
        out_op = std::move(v);
        return true;
    }
    if (op_name == "clear_boss_health") {
        out_op = ClearBossHealthOp{};
        return true;
    }
    if (op_name == "set_battle_time") {
        SetBattleTimeOp v;
        if (!read_required_object(item, "config", json_path, v.config, out_error)) {
            return false;
        }
        out_op = std::move(v);
        return true;
    }
    if (op_name == "clear_battle_time") {
        out_op = ClearBattleTimeOp{};
        return true;
    }
    if (op_name == "create_action") {
        CreateActionOp v;
        if (!read_required_string(item, "name", json_path, v.name, out_error)) {
            return false;
        }
        if (item.contains("steps")) {
            if (!item["steps"].is_array()) {
                out_error = make_op_error("ARRAY_KIND", json_path + "/steps", "'steps' must be an array.");
                return false;
            }
            for (std::size_t i = 0; i < item["steps"].size(); ++i) {
                if (!item["steps"][i].is_object()) {
                    out_error = make_op_error("OBJECT_KIND", json_path + "/steps/" + std::to_string(i), "Step must be an object.");
                    return false;
                }
                v.steps.push_back(item["steps"][i]);
            }
        }
        out_op = std::move(v);
        return true;
    }
    if (op_name == "clone_action") {
        CloneActionOp v;
        if (!read_required_string(item, "source_name", json_path, v.source_name, out_error) ||
            !read_required_string(item, "new_name", json_path, v.new_name, out_error)) {
            return false;
        }
        out_op = std::move(v);
        return true;
    }
    if (op_name == "rename_action") {
        RenameActionOp v;
        if (!read_required_string(item, "old_name", json_path, v.old_name, out_error) ||
            !read_required_string(item, "new_name", json_path, v.new_name, out_error)) {
            return false;
        }
        out_op = std::move(v);
        return true;
    }
    if (op_name == "delete_action") {
        DeleteActionOp v;
        if (!read_required_string(item, "name", json_path, v.name, out_error)) {
            return false;
        }
        out_op = std::move(v);
        return true;
    }
    if (op_name == "insert_action_step") {
        InsertActionStepOp v;
        if (!read_required_string(item, "action_name", json_path, v.action_name, out_error) ||
            !read_required_object(item, "step", json_path, v.step, out_error) ||
            !read_optional_index(item, "index", json_path, v.index, out_error)) {
            return false;
        }
        out_op = std::move(v);
        return true;
    }
    if (op_name == "replace_action_step") {
        ReplaceActionStepOp v;
        if (!read_required_string(item, "action_name", json_path, v.action_name, out_error) ||
            !read_required_index(item, "index", json_path, v.index, out_error) ||
            !read_required_object(item, "step", json_path, v.step, out_error)) {
            return false;
        }
        out_op = std::move(v);
        return true;
    }
    if (op_name == "update_action_step") {
        UpdateActionStepOp v;
        if (!read_required_string(item, "action_name", json_path, v.action_name, out_error) ||
            !read_required_index(item, "index", json_path, v.index, out_error) ||
            !read_required_object(item, "fields", json_path, v.fields, out_error)) {
            return false;
        }
        out_op = std::move(v);
        return true;
    }
    if (op_name == "move_action_step") {
        MoveActionStepOp v;
        if (!read_required_string(item, "action_name", json_path, v.action_name, out_error) ||
            !read_required_index(item, "from_index", json_path, v.from_index, out_error) ||
            !read_required_index(item, "to_index", json_path, v.to_index, out_error)) {
            return false;
        }
        out_op = std::move(v);
        return true;
    }
    if (op_name == "delete_action_step") {
        DeleteActionStepOp v;
        if (!read_required_string(item, "action_name", json_path, v.action_name, out_error) ||
            !read_required_index(item, "index", json_path, v.index, out_error)) {
            return false;
        }
        out_op = std::move(v);
        return true;
    }
    if (op_name == "create_condition") {
        CreateConditionOp v;
        if (!read_required_string(item, "name", json_path, v.name, out_error) ||
            !read_required_object(item, "config", json_path, v.config, out_error)) {
            return false;
        }
        out_op = std::move(v);
        return true;
    }
    if (op_name == "clone_condition") {
        CloneConditionOp v;
        if (!read_required_string(item, "source_name", json_path, v.source_name, out_error) ||
            !read_required_string(item, "new_name", json_path, v.new_name, out_error)) {
            return false;
        }
        out_op = std::move(v);
        return true;
    }
    if (op_name == "rename_condition") {
        RenameConditionOp v;
        if (!read_required_string(item, "old_name", json_path, v.old_name, out_error) ||
            !read_required_string(item, "new_name", json_path, v.new_name, out_error)) {
            return false;
        }
        out_op = std::move(v);
        return true;
    }
    if (op_name == "replace_condition") {
        ReplaceConditionOp v;
        if (!read_required_string(item, "name", json_path, v.name, out_error) ||
            !read_required_object(item, "config", json_path, v.config, out_error)) {
            return false;
        }
        out_op = std::move(v);
        return true;
    }
    if (op_name == "update_condition") {
        UpdateConditionOp v;
        if (!read_required_string(item, "name", json_path, v.name, out_error) ||
            !read_required_object(item, "fields", json_path, v.fields, out_error)) {
            return false;
        }
        out_op = std::move(v);
        return true;
    }
    if (op_name == "delete_condition") {
        DeleteConditionOp v;
        if (!read_required_string(item, "name", json_path, v.name, out_error)) {
            return false;
        }
        out_op = std::move(v);
        return true;
    }
    if (op_name == "add_condition_dependency") {
        AddConditionDependencyOp v;
        if (!read_required_string(item, "condition_name", json_path, v.condition_name, out_error) ||
            !read_required_string(item, "relation", json_path, v.relation, out_error) ||
            !read_required_string(item, "referenced_condition", json_path, v.referenced_condition, out_error) ||
            !read_optional_index(item, "index", json_path, v.index, out_error)) {
            return false;
        }
        if (v.relation != "and" && v.relation != "or") {
            out_error = make_op_error("FIELD_ENUM", json_path + "/relation", "'relation' must be 'and' or 'or'.");
            return false;
        }
        out_op = std::move(v);
        return true;
    }
    if (op_name == "remove_condition_dependency") {
        RemoveConditionDependencyOp v;
        if (!read_required_string(item, "condition_name", json_path, v.condition_name, out_error) ||
            !read_required_string(item, "relation", json_path, v.relation, out_error) ||
            !read_required_index(item, "index", json_path, v.index, out_error)) {
            return false;
        }
        if (v.relation != "and" && v.relation != "or") {
            out_error = make_op_error("FIELD_ENUM", json_path + "/relation", "'relation' must be 'and' or 'or'.");
            return false;
        }
        out_op = std::move(v);
        return true;
    }
    if (op_name == "move_condition_dependency") {
        MoveConditionDependencyOp v;
        if (!read_required_string(item, "condition_name", json_path, v.condition_name, out_error) ||
            !read_required_string(item, "relation", json_path, v.relation, out_error) ||
            !read_required_index(item, "from_index", json_path, v.from_index, out_error) ||
            !read_required_index(item, "to_index", json_path, v.to_index, out_error)) {
            return false;
        }
        if (v.relation != "and" && v.relation != "or") {
            out_error = make_op_error("FIELD_ENUM", json_path + "/relation", "'relation' must be 'and' or 'or'.");
            return false;
        }
        out_op = std::move(v);
        return true;
    }
    if (op_name == "create_state") {
        CreateStateOp v;
        if (!read_required_string(item, "name", json_path, v.name, out_error)) {
            return false;
        }
        if (item.contains("desc") && !item["desc"].is_null()) {
            std::string d;
            if (!read_any_string(item, "desc", json_path, d, out_error)) {
                return false;
            }
            v.desc = std::move(d);
        }
        out_op = std::move(v);
        return true;
    }
    if (op_name == "clone_state") {
        CloneStateOp v;
        if (!read_required_string(item, "source_name", json_path, v.source_name, out_error) ||
            !read_required_string(item, "new_name", json_path, v.new_name, out_error)) {
            return false;
        }
        out_op = std::move(v);
        return true;
    }
    if (op_name == "rename_state") {
        RenameStateOp v;
        if (!read_required_string(item, "old_name", json_path, v.old_name, out_error) ||
            !read_required_string(item, "new_name", json_path, v.new_name, out_error)) {
            return false;
        }
        out_op = std::move(v);
        return true;
    }
    if (op_name == "delete_state") {
        DeleteStateOp v;
        if (!read_required_string(item, "name", json_path, v.name, out_error)) {
            return false;
        }
        out_op = std::move(v);
        return true;
    }
    if (op_name == "set_state_desc") {
        SetStateDescOp v;
        if (!read_required_string(item, "state_name", json_path, v.state_name, out_error) ||
            !read_any_string(item, "desc", json_path, v.desc, out_error)) {
            return false;
        }
        out_op = std::move(v);
        return true;
    }
    if (op_name == "clear_state_desc") {
        ClearStateDescOp v;
        if (!read_required_string(item, "state_name", json_path, v.state_name, out_error)) {
            return false;
        }
        out_op = std::move(v);
        return true;
    }
    if (op_name == "set_state_action") {
        SetStateActionOp v;
        if (!read_required_string(item, "state_name", json_path, v.state_name, out_error) ||
            !read_required_string(item, "action_name", json_path, v.action_name, out_error)) {
            return false;
        }
        out_op = std::move(v);
        return true;
    }
    if (op_name == "clear_state_action") {
        ClearStateActionOp v;
        if (!read_required_string(item, "state_name", json_path, v.state_name, out_error)) {
            return false;
        }
        out_op = std::move(v);
        return true;
    }
    if (op_name == "set_default_transition") {
        SetDefaultTransitionOp v;
        if (!read_required_string(item, "state_name", json_path, v.state_name, out_error) ||
            !read_required_string(item, "target_state", json_path, v.target_state, out_error)) {
            return false;
        }
        out_op = std::move(v);
        return true;
    }
    if (op_name == "clear_default_transition") {
        ClearDefaultTransitionOp v;
        if (!read_required_string(item, "state_name", json_path, v.state_name, out_error)) {
            return false;
        }
        out_op = std::move(v);
        return true;
    }
    if (op_name == "set_action_fail_transition") {
        SetActionFailTransitionOp v;
        if (!read_required_string(item, "state_name", json_path, v.state_name, out_error) ||
            !read_required_string(item, "target_state", json_path, v.target_state, out_error)) {
            return false;
        }
        out_op = std::move(v);
        return true;
    }
    if (op_name == "clear_action_fail_transition") {
        ClearActionFailTransitionOp v;
        if (!read_required_string(item, "state_name", json_path, v.state_name, out_error)) {
            return false;
        }
        out_op = std::move(v);
        return true;
    }
    if (op_name == "insert_condition_transition") {
        InsertConditionTransitionOp v;
        if (!read_required_string(item, "state_name", json_path, v.state_name, out_error) ||
            !read_required_string(item, "condition_name", json_path, v.condition_name, out_error) ||
            !read_required_string(item, "target_state", json_path, v.target_state, out_error) ||
            !read_optional_index(item, "index", json_path, v.index, out_error)) {
            return false;
        }
        out_op = std::move(v);
        return true;
    }
    if (op_name == "update_condition_transition") {
        UpdateConditionTransitionOp v;
        if (!read_required_string(item, "state_name", json_path, v.state_name, out_error) ||
            !read_required_index(item, "index", json_path, v.index, out_error)) {
            return false;
        }
        if (item.contains("condition_name") && !item["condition_name"].is_null()) {
            std::string cond;
            if (!read_required_string(item, "condition_name", json_path, cond, out_error)) {
                return false;
            }
            v.condition_name = std::move(cond);
        }
        if (item.contains("target_state") && !item["target_state"].is_null()) {
            std::string target;
            if (!read_required_string(item, "target_state", json_path, target, out_error)) {
                return false;
            }
            v.target_state = std::move(target);
        }
        if (!v.condition_name.has_value() && !v.target_state.has_value()) {
            out_error = make_op_error("MISSING_REQUIRED_FIELD", json_path, "update_condition_transition requires 'condition_name' and/or 'target_state'.");
            return false;
        }
        out_op = std::move(v);
        return true;
    }
    if (op_name == "move_condition_transition") {
        MoveConditionTransitionOp v;
        if (!read_required_string(item, "state_name", json_path, v.state_name, out_error) ||
            !read_required_index(item, "from_index", json_path, v.from_index, out_error) ||
            !read_required_index(item, "to_index", json_path, v.to_index, out_error)) {
            return false;
        }
        out_op = std::move(v);
        return true;
    }
    if (op_name == "delete_condition_transition") {
        DeleteConditionTransitionOp v;
        if (!read_required_string(item, "state_name", json_path, v.state_name, out_error) ||
            !read_required_index(item, "index", json_path, v.index, out_error)) {
            return false;
        }
        out_op = std::move(v);
        return true;
    }

    out_error = make_op_error("INVALID_OPERATION", json_path + "/op", "Unsupported authoring operation '" + op_name + "'.");
    return false;
}

bool decode_operation_batch(
        const nlohmann::ordered_json& batch_json,
        OperationBatch& out_batch,
        std::vector<WorkflowErrors>& out_errors
)
{
    out_batch.clear();
    out_errors.clear();
    if (!batch_json.is_array()) {
        out_errors.push_back(make_op_error("ARRAY_KIND", "/operations", "'operations' must be an array."));
        return false;
    }
    if (batch_json.size() > 1000) {
        out_errors.push_back(make_op_error("INVALID_OPERATION", "/operations", "Operation batch exceeds maximum size of 1000."));
        return false;
    }
    out_batch.reserve(batch_json.size());
    for (std::size_t i = 0; i < batch_json.size(); ++i) {
        AuthoringOperation op;
        WorkflowErrors err;
        if (!decode_authoring_operation(batch_json[i], "/operations/" + std::to_string(i), op, err)) {
            out_errors.push_back(std::move(err));
            return false;
        }
        out_batch.push_back(std::move(op));
    }
    return true;
}

nlohmann::ordered_json encode_authoring_operation(const AuthoringOperation& op)
{
    OrderedJson out = {{"op", authoring_operation_name(op)}};
    std::visit([&](const auto& concrete) {
        using T = std::decay_t<decltype(concrete)>;
        if constexpr (std::is_same_v<T, SetStartStateOp>) {
            out["state_name"] = concrete.state_name;
        } else if constexpr (std::is_same_v<T, SetBattleTypeOp>) {
            out["battle_type"] = concrete.battle_type;
        } else if constexpr (std::is_same_v<T, SetFormationOp>) {
            if (concrete.front) out["front"] = *concrete.front;
            if (concrete.back) out["back"] = *concrete.back;
            if (concrete.slot_count) out["slot_count"] = *concrete.slot_count;
            if (concrete.all_appeared_skills) out["all_appeared_skills"] = *concrete.all_appeared_skills;
        } else if constexpr (std::is_same_v<T, SetYoloSettingOp>) {
            if (concrete.model) out["model"] = *concrete.model;
            if (concrete.nms_type) out["nms_type"] = *concrete.nms_type;
            if (concrete.update_interval) out["update_interval"] = *concrete.update_interval;
        } else if constexpr (std::is_same_v<T, SetBossHealthOp> || std::is_same_v<T, SetBattleTimeOp>) {
            out["config"] = concrete.config;
        } else if constexpr (std::is_same_v<T, CreateActionOp>) {
            out["name"] = concrete.name;
            out["steps"] = concrete.steps;
        } else if constexpr (std::is_same_v<T, CloneActionOp> || std::is_same_v<T, CloneConditionOp> || std::is_same_v<T, CloneStateOp>) {
            out["source_name"] = concrete.source_name;
            out["new_name"] = concrete.new_name;
        } else if constexpr (std::is_same_v<T, RenameActionOp> || std::is_same_v<T, RenameConditionOp> || std::is_same_v<T, RenameStateOp>) {
            out["old_name"] = concrete.old_name;
            out["new_name"] = concrete.new_name;
        } else if constexpr (std::is_same_v<T, DeleteActionOp> || std::is_same_v<T, DeleteConditionOp> || std::is_same_v<T, DeleteStateOp>) {
            out["name"] = concrete.name;
        } else if constexpr (std::is_same_v<T, InsertActionStepOp>) {
            out["action_name"] = concrete.action_name;
            out["step"] = concrete.step;
            if (concrete.index) out["index"] = *concrete.index;
        } else if constexpr (std::is_same_v<T, ReplaceActionStepOp>) {
            out["action_name"] = concrete.action_name;
            out["index"] = concrete.index;
            out["step"] = concrete.step;
        } else if constexpr (std::is_same_v<T, UpdateActionStepOp>) {
            out["action_name"] = concrete.action_name;
            out["index"] = concrete.index;
            out["fields"] = concrete.fields;
        } else if constexpr (std::is_same_v<T, MoveActionStepOp>) {
            out["action_name"] = concrete.action_name;
            out["from_index"] = concrete.from_index;
            out["to_index"] = concrete.to_index;
        } else if constexpr (std::is_same_v<T, DeleteActionStepOp>) {
            out["action_name"] = concrete.action_name;
            out["index"] = concrete.index;
        } else if constexpr (std::is_same_v<T, CreateConditionOp> || std::is_same_v<T, ReplaceConditionOp>) {
            out["name"] = concrete.name;
            out["config"] = concrete.config;
        } else if constexpr (std::is_same_v<T, UpdateConditionOp>) {
            out["name"] = concrete.name;
            out["fields"] = concrete.fields;
        } else if constexpr (std::is_same_v<T, AddConditionDependencyOp>) {
            out["condition_name"] = concrete.condition_name;
            out["relation"] = concrete.relation;
            out["referenced_condition"] = concrete.referenced_condition;
            if (concrete.index) out["index"] = *concrete.index;
        } else if constexpr (std::is_same_v<T, RemoveConditionDependencyOp>) {
            out["condition_name"] = concrete.condition_name;
            out["relation"] = concrete.relation;
            out["index"] = concrete.index;
        } else if constexpr (std::is_same_v<T, MoveConditionDependencyOp>) {
            out["condition_name"] = concrete.condition_name;
            out["relation"] = concrete.relation;
            out["from_index"] = concrete.from_index;
            out["to_index"] = concrete.to_index;
        } else if constexpr (std::is_same_v<T, CreateStateOp>) {
            out["name"] = concrete.name;
            if (concrete.desc) out["desc"] = *concrete.desc;
        } else if constexpr (std::is_same_v<T, SetStateDescOp>) {
            out["state_name"] = concrete.state_name;
            out["desc"] = concrete.desc;
        } else if constexpr (std::is_same_v<T, ClearStateDescOp> || std::is_same_v<T, ClearStateActionOp> ||
                             std::is_same_v<T, ClearDefaultTransitionOp> || std::is_same_v<T, ClearActionFailTransitionOp>) {
            out["state_name"] = concrete.state_name;
        } else if constexpr (std::is_same_v<T, SetStateActionOp>) {
            out["state_name"] = concrete.state_name;
            out["action_name"] = concrete.action_name;
        } else if constexpr (std::is_same_v<T, SetDefaultTransitionOp> || std::is_same_v<T, SetActionFailTransitionOp>) {
            out["state_name"] = concrete.state_name;
            out["target_state"] = concrete.target_state;
        } else if constexpr (std::is_same_v<T, InsertConditionTransitionOp>) {
            out["state_name"] = concrete.state_name;
            out["condition_name"] = concrete.condition_name;
            out["target_state"] = concrete.target_state;
            if (concrete.index) out["index"] = *concrete.index;
        } else if constexpr (std::is_same_v<T, UpdateConditionTransitionOp>) {
            out["state_name"] = concrete.state_name;
            out["index"] = concrete.index;
            if (concrete.condition_name) out["condition_name"] = *concrete.condition_name;
            if (concrete.target_state) out["target_state"] = *concrete.target_state;
        } else if constexpr (std::is_same_v<T, MoveConditionTransitionOp>) {
            out["state_name"] = concrete.state_name;
            out["from_index"] = concrete.from_index;
            out["to_index"] = concrete.to_index;
        } else if constexpr (std::is_same_v<T, DeleteConditionTransitionOp>) {
            out["state_name"] = concrete.state_name;
            out["index"] = concrete.index;
        }
    }, op);
    return out;
}

BAAS_NAMESPACE_END
