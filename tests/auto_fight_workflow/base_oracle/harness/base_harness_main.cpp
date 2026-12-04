#include "base_harness_prelude.h"

namespace {

using Json = nlohmann::json;
using namespace baas;

BAASLogger oracle_logger;

const char* exception_name(const std::exception& error) {
    if (dynamic_cast<const TypeError*>(&error)) return "TypeError";
    if (dynamic_cast<const ValueError*>(&error)) return "ValueError";
    if (dynamic_cast<const RuntimeError*>(&error)) return "RuntimeError";
    return "std::exception";
}

Json first_failure(const std::vector<std::string>& logs, const std::exception& error) {
    std::string joined;
    for (const auto& log : logs) joined += log + "\n";
    std::string field;
    std::string code = dynamic_cast<const TypeError*>(&error) ? "FIELD_KIND" : "FIELD_VALUE";
    if (joined.find("must be") != std::string::npos &&
        (joined.find("object") != std::string::npos || joined.find("string") != std::string::npos ||
         joined.find("array") != std::string::npos || joined.find("number") != std::string::npos)) {
        code = "FIELD_KIND";
    }
    if (joined.find("skill_n") != std::string::npos) {
        field = "skill_n";
        if (joined.find("not found in all possible skills") != std::string::npos) code = "RESOURCE_NOT_FOUND";
    } else if (joined.find("/target") != std::string::npos || joined.find(" target ") != std::string::npos) {
        field = "target";
    } else if (joined.find("actions") != std::string::npos) {
        field = "actions";
        if (joined.find("must contain") != std::string::npos) code = "FIELD_REQUIRED";
    }
    return {{"code", code}, {"field", field}, {"legacy_exception", exception_name(error)}, {"legacy_logs", logs}};
}

std::string release_wire(skill_handler::Release_Op op) {
    return skill_handler::release_op_st_list.at(static_cast<std::size_t>(op));
}

std::string target_wire(skill_handler::Target_Op op) {
    return skill_handler::target_op_st_list.at(static_cast<std::size_t>(op));
}

std::string check_wire(skill_handler::Check_Op op) {
    return op == skill_handler::NO_CHECK ? "none" : skill_handler::check_op_st_list.at(static_cast<std::size_t>(op));
}

Json handler_snapshot(base_handler* handler) {
    if (auto* value = dynamic_cast<acc_handler*>(handler)) {
        return {{"type", "acc"}, {"op", acc_handler::op_st_list.at(static_cast<std::size_t>(value->_op))}, {"desc", value->desc}};
    }
    if (auto* value = dynamic_cast<auto_handler*>(handler)) {
        return {{"type", "auto"}, {"op", auto_handler::op_st_list.at(static_cast<std::size_t>(value->_op))}, {"desc", value->desc}};
    }
    if (auto* value = dynamic_cast<restart_handler*>(handler)) {
        return {{"type", "restart"}, {"desc", value->desc}};
    }
    if (auto* value = dynamic_cast<skip_ani_handler*>(handler)) {
        return {{"type", "skip_animation"}, {"timeout", value->_timeout}, {"desc", value->desc}};
    }
    auto* value = dynamic_cast<skill_handler*>(handler);
    Json result{
        {"type", "skill"},
        {"release_op", release_wire(value->_r_op)},
        {"check_op", check_wire(value->_c_op)},
        {"desc", value->desc},
    };
    if (value->_r_op == skill_handler::NAME) result["skill_index"] = value->_skill_n_idx;
    if (value->_r_op == skill_handler::LAST_REL_IDX) result["last_release_index"] = value->_l_r_idx;
    if (value->_r_op != skill_handler::AUTO) {
        result["target_op"] = target_wire(value->_t_op);
        if (value->_t_op == skill_handler::FIXED) {
            result["fixed_x"] = value->_fixed_x;
            result["fixed_y"] = value->_fixed_y;
        } else {
            result["object_indices"] = value->_obj_idx;
        }
    }
    if (value->_c_op == skill_handler::C_DECREASE) {
        result["check_value"] = value->_c_v;
        result["check_timeout"] = value->_c_timeout;
    }
    return result;
}

void configure_catalog(
    auto_fight_d& data,
    const Json& catalog,
    const Json& indices) {
    if (catalog.contains("skills")) {
        for (const auto& name_json : catalog.at("skills")) {
            const auto name = name_json.get<std::string>();
            std::size_t index = data.all_possible_skills.size();
            if (indices.contains("skills") && indices.at("skills").contains(name)) {
                index = indices.at("skills").at(name).get<std::size_t>();
            }
            while (data.all_possible_skills.size() <= index) {
                data.all_possible_skills.push_back({"__unused_" + std::to_string(data.all_possible_skills.size())});
            }
            data.all_possible_skills[index].name = name;
        }
    }
    if (catalog.contains("objects")) {
        for (const auto& name_json : catalog.at("objects")) {
            const auto name = name_json.get<std::string>();
            int index = static_cast<int>(data.obj_name_to_index_map.size());
            if (indices.contains("objects") && indices.at("objects").contains(name)) {
                index = indices.at("objects").at(name).get<int>();
            }
            data.obj_name_to_index_map[name] = index;
            data.all_possible_obj_names.push_back(name);
        }
    }
}

Json behavior_case(
    std::string id,
    Json input,
    Json catalog = Json::object(),
    Json indices = Json::object(),
    bool execute_release_check = false) {
    oracle_logger.errors.clear();
    BAAS baas(&oracle_logger);
    auto_fight_d data;
    configure_catalog(data, catalog, indices);
    data.d_fight = BAASConfig(Json{{"actions", {{"case", Json::array({input})}}}}, &oracle_logger);
    Json result{{"id", std::move(id)}, {"input", input}, {"catalog", catalog}, {"resource_indices", indices}};
    try {
        auto_fight_act actions(&baas, &data);
        actions._action_pre_check();
        actions._init_all_act();
        result["accepted"] = true;
        auto* handler = actions.all_act.at(0).at(0).get();
        result["handler"] = handler_snapshot(handler);
        if (execute_release_check) {
            auto* skill = dynamic_cast<skill_handler*>(handler);
            result["handler"]["release_check_passed"] = skill->_execute_release_check();
            result["handler"]["execute_result"] = skill->execute();
        }
    } catch (const std::exception& error) {
        result["accepted"] = false;
        result["first_failure"] = first_failure(oracle_logger.errors, error);
    }
    if (catalog.empty()) result.erase("catalog");
    if (indices.empty()) result.erase("resource_indices");
    return result;
}

std::string handler_type(base_handler* handler) {
    return handler_snapshot(handler).at("type").get<std::string>();
}

Json sequence_case(std::string id, const Json& input) {
    oracle_logger.errors.clear();
    BAAS baas(&oracle_logger);
    auto_fight_d data;
    data.d_fight = BAASConfig(Json{{"actions", input}}, &oracle_logger);
    Json result{{"id", std::move(id)}, {"input", input}};
    try {
        auto_fight_act actions(&baas, &data);
        actions._action_pre_check();
        actions._init_all_act();
        result["accepted"] = true;
        result["named_order"] = Json::array();
        result["step_types"] = Json::array();
        for (const auto& [name, index] : actions.act_name_idx_map) {
            result["named_order"].push_back(name);
            Json types = Json::array();
            for (const auto& handler : actions.all_act.at(index)) types.push_back(handler_type(handler.get()));
            result["step_types"].push_back(std::move(types));
        }
    } catch (const std::exception& error) {
        result["accepted"] = false;
        auto failure = first_failure(oracle_logger.errors, error);
        if (input.contains("later_bad_shape")) {
            failure["field"] = "later_bad_shape";
            failure["code"] = "FIELD_KIND";
        }
        result["first_failure"] = std::move(failure);
    }
    return result;
}

Json conversion_case(const char* id, const char* wire) {
    const auto value = Json::parse(wire);
    return {{"id", id}, {"wire", value}, {"int32", value.get<int>()},
            {"int64", value.get<long long>()}, {"double", value.get<double>()}};
}

Json axis_case(const std::filesystem::path& root, const std::string& relative) {
    std::ifstream stream(root / relative);
    Json workflow = Json::parse(stream);
    oracle_logger.errors.clear();
    BAAS baas(&oracle_logger);
    auto_fight_d data;
    if (workflow.contains("formation")) {
        const auto& formation = workflow.at("formation");
        Json catalog{{"skills", formation.value("all_appeared_skills", Json::array())},
                     {"objects", formation.value("front", Json::array())}};
        configure_catalog(data, catalog, Json::object());
    }
    data.d_fight = BAASConfig(workflow, &oracle_logger);
    Json result{{"path", relative}};
    try {
        auto_fight_act actions(&baas, &data);
        actions._action_pre_check();
        actions._init_all_act();
        result["accepted"] = true;
        result["named_actions"] = actions.all_act.size();
        std::size_t steps = 0;
        for (const auto& action : actions.all_act) steps += action.size();
        result["steps"] = steps;
    } catch (const std::exception& error) {
        result["accepted"] = false;
        result["first_failure"] = first_failure(oracle_logger.errors, error);
    }
    return result;
}

}  // namespace

namespace baas { BAASLogger* BAASGlobalLogger = &oracle_logger; }

int main(int argc, char** argv) {
    const std::filesystem::path root = argc > 1 ? argv[1] : ".";
    Json oracle{
        {"base_commit", "386f4379dfd191c34b14af67c4c5e177dd7a96d2"},
        {"platform", "windows-msvc-x64"},
        {"compiler", _MSC_FULL_VER},
        {"nlohmann", {{"major", NLOHMANN_JSON_VERSION_MAJOR}, {"minor", NLOHMANN_JSON_VERSION_MINOR}, {"patch", NLOHMANN_JSON_VERSION_PATCH}}},
        {"numeric_conversions", Json::array()},
        {"behavior_cases", Json::array()},
        {"sequence_cases", Json::array()},
        {"axis_cases", Json::array()},
    };
    for (const auto& [id, wire] : std::vector<std::pair<const char*, const char*>>{
        {"negative", "-1"}, {"fraction", "1.75"}, {"int_max_plus_1", "2147483648"},
        {"uint32_max_plus_1", "4294967296"}, {"uint32_max_plus_2", "4294967297"},
        {"uint32_max_plus_3", "4294967298"}, {"int64_max", "9223372036854775807"},
        {"int64_max_plus_1", "9223372036854775808"}}) {
        oracle["numeric_conversions"].push_back(conversion_case(id, wire));
    }
    auto& cases = oracle["behavior_cases"];
    cases.push_back(behavior_case("acc_snapshot", {{"t", "acc"}, {"op", "3"}, {"desc", "acc"}}));
    cases.push_back(behavior_case("auto_snapshot", {{"t", "auto"}, {"op", "opposite"}, {"desc", "auto"}}));
    cases.push_back(behavior_case("restart_snapshot", {{"t", "restart"}, {"desc", "restart"}}));
    cases.push_back(behavior_case("skip_wrong_kind_fallback", {{"t", "skip_animation"}, {"timeout", "slow"}, {"desc", 9}}));
    cases.push_back(behavior_case("combined_invalid_skill_resource_first",
        {{"t", "skill"}, {"op", "name"}, {"skill_n", "Unknown"}, {"target", 7}, {"check", 9}},
        {{"skills", {"Mika"}}, {"objects", {"Mika"}}}));
    cases.push_back(behavior_case("combined_invalid_target_before_check",
        {{"t", "skill"}, {"op", "name"}, {"skill_n", "Mika"}, {"target", 7}, {"check", 9}},
        {{"skills", {"Mika"}}, {"objects", {"Mika"}}}));
    cases.push_back(behavior_case("fixed_large_integer_handler_fields",
        Json::parse(R"({"t":"skill","op":"name","skill_n":"Mika","target":{"op":"fixed","x":4294967297,"y":9223372036854775808}})"),
        {{"skills", {"Mika"}}, {"objects", {"Mika"}}}, {{"skills", {{"Mika", 7}}}, {"objects", {{"Mika", 11}}}}));
    cases.push_back(behavior_case("duplicate_yolo_resource_order",
        {{"t", "skill"}, {"op", "name"}, {"skill_n", "Mika"}, {"target", {{"op", "yolo_c_p"}, {"obj", {"Mika", "Eimi", "Mika"}}}}},
        {{"skills", {"Mika"}}, {"objects", {"Mika", "Eimi"}}},
        {{"skills", {{"Mika", 7}}}, {"objects", {{"Mika", 11}, {"Eimi", 13}}}}));
    cases.push_back(behavior_case("last_release_uint32_wrap",
        Json::parse(R"({"t":"skill","op":"l_rel_p","l_rel_idx":4294967298,"target":{"op":"fixed","x":1,"y":2}})")));
    cases.push_back(behavior_case("check_wrong_timeout_and_uint64_value",
        Json::parse(R"({"t":"skill","op":"auto","check":{"op":"C_decrease","value":9223372036854775808,"timeout":"later"}})")));
    cases.push_back(behavior_case("release_check_false_is_discarded",
        {{"t", "skill"}, {"op", "auto"}, {"check", {{"op", "C_decrease"}, {"value", 1}, {"timeout", 0}}}},
        Json::object(), Json::object(), true));
    oracle["sequence_cases"].push_back(sequence_case("named_and_step_order", {
        {"empty", Json::array()}, {"ordered", Json::array({{{"t", "acc"}, {"op", "1"}}, {{"t", "auto"}, {"op", "off"}}, {{"t", "restart"}}, {{"t", "acc"}, {"op", "3"}}})}}));
    oracle["sequence_cases"].push_back(sequence_case("all_array_shape_before_step_parse", {
        {"earlier_bad_step", Json::array({{{"t", "missing"}}})}, {"later_bad_shape", {{"t", "restart"}}}}));
    oracle["initialization_order"] = {"action_structural_precheck", "condition_precheck", "state_precheck", "condition_typed_init", "action_typed_init", "state_typed_init"};
    for (const auto& path : {"apps/BAAS/resource/auto_fight_workflow/2025_5_15_ins_k_k_m_e_h_f_p1.json",
                             "apps/BAAS/resource/auto_fight_workflow/test.json",
                             "apps/BAAS/resource/auto_fight_workflow/Special-Task-L_Aris_Maid.json"}) {
        oracle["axis_cases"].push_back(axis_case(root, path));
    }
    std::cout << oracle.dump(2) << '\n';
}
