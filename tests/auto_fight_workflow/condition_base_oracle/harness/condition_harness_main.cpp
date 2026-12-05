#include "condition_harness_prelude.h"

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
    if (joined.find("requires [ value ]") != std::string::npos) field = "value";
    else if (joined.find("requires [ range ]") != std::string::npos) field = "range";
    else if (joined.find("requires [ p ]") != std::string::npos) field = "p";
    for (const auto& candidate : {"type", "op", "value", "range", "p", "name", "conditions", "single condition"}) {
        if (!field.empty()) break;
        if (joined.find("[ " + std::string{candidate} + " ]") != std::string::npos) {
            field = candidate == std::string{"single condition"} ? "condition" : candidate;
            break;
        }
    }
    std::string code = dynamic_cast<const TypeError*>(&error) ? "FIELD_KIND" : "FIELD_VALUE";
    if (joined.find("not found in all possible skills") != std::string::npos) code = "RESOURCE_NOT_FOUND";
    else if (joined.find("not found") != std::string::npos || joined.find("must contain") != std::string::npos ||
             joined.find("requires [") != std::string::npos) code = "FIELD_REQUIRED";
    else if (joined.find("Undefined condition") != std::string::npos) code = "REFERENCE_NOT_FOUND";
    return {{"code", code}, {"field", field}, {"legacy_exception", exception_name(error)}, {"legacy_logs", logs}};
}

void configure(AutoFight& fight, const Json& skills, int slot_count) {
    fight.d_auto_f.slot_count = slot_count;
    fight.d_auto_f.skills.resize(static_cast<std::size_t>(std::max(slot_count, 0)));
    fight.d_auto_f.each_slot_possible_templates.resize(static_cast<std::size_t>(std::max(slot_count, 0)));
    for (const auto& skill : skills) fight.d_auto_f.all_possible_skills.push_back({skill.get<std::string>()});
}

Json common_snapshot(const BaseCondition& condition) {
    return {
        {"timeout", condition.timeout},
        {"and_indices", condition.and_conditions},
        {"or_indices", condition.or_conditions},
        {"desc", condition.desc},
    };
}

Json optional_bool(const std::optional<bool>& value) {
    return value.has_value() ? Json(*value) : Json(nullptr);
}

Json condition_snapshot(const BaseCondition& condition) {
    Json result = common_snapshot(condition);
    if (dynamic_cast<const AndCombinedCondition*>(&condition)) {
        result["type"] = "and_combined";
    } else if (dynamic_cast<const OrCombinedCondition*>(&condition)) {
        result["type"] = "or_combined";
    } else if (const auto* value = dynamic_cast<const CostCondition*>(&condition)) {
        result["type"] = "cost";
        result["op"] = CostCondition::op_st_list.at(static_cast<std::size_t>(value->_op));
        if (value->_op == CostCondition::IN_RANGE) {
            result["range"] = {value->_range_min, value->_range_max};
        } else {
            result["value"] = value->_value;
        }
    } else if (const auto* value = dynamic_cast<const SkillNameCondition*>(&condition)) {
        result["type"] = "skill_name";
        result["op"] = SkillNameCondition::op_st_list.at(static_cast<std::size_t>(value->_op));
        result["name"] = value->_skill_name;
        result["skill_index"] = value->_skill_idx;
        if (value->_op == SkillNameCondition::AT || value->_op == SkillNameCondition::AT_READY) {
            result["p"] = value->_p;
        }
    } else if (const auto* value = dynamic_cast<const BossHealthCondition*>(&condition)) {
        result["type"] = "boss_health";
        result["op"] = BossHealthCondition::op_st_list.at(static_cast<std::size_t>(value->_op));
        if (value->_op == BossHealthCondition::C_IN_RANGE) {
            result["range"] = {value->_range_min, value->_range_max};
        } else {
            result["value"] = value->_value;
        }
    } else if (const auto* value = dynamic_cast<const BattleTimeCondition*>(&condition)) {
        result["type"] = "battle_time";
        result["op"] = BattleTimeCondition::op_st_list.at(static_cast<std::size_t>(value->_op));
        if (value->_op == BattleTimeCondition::IN_RANGE) {
            result["range"] = {value->_range_min, value->_range_max};
        } else {
            result["value"] = value->_value;
        }
    }
    return result;
}

Json parse_case(
    std::string id,
    Json input,
    Json skills = Json::array(),
    int slot_count = 3,
    Json siblings = Json::object()) {
    oracle_logger.errors.clear();
    BAAS baas(&oracle_logger);
    AutoFight fight(&baas);
    configure(fight, skills, slot_count);
    Json conditions = Json::object();
    conditions["case"] = input;
    for (const auto& [name, value] : siblings.items()) conditions[name] = value;
    fight.d_auto_f.d_fight = BAASConfig(Json{{"conditions", conditions}}, &oracle_logger);
    Json result{{"id", std::move(id)}, {"input", input}, {"skills", skills}, {"slot_count", slot_count}};
    if (!siblings.empty()) result["siblings"] = siblings;
    try {
        fight._condition_pre_check();
        fight._init_all_cond();
        result["accepted"] = true;
        result["snapshot"] = condition_snapshot(*fight.all_cond.at(fight._cond_name_idx_map.at("case")));
    } catch (const std::exception& error) {
        result["accepted"] = false;
        result["first_failure"] = first_failure(oracle_logger.errors, error);
    }
    if (skills.empty()) result.erase("skills");
    if (slot_count == 3) result.erase("slot_count");
    return result;
}

Json precheck_case(std::string id, Json conditions, Json members = Json::array()) {
    oracle_logger.errors.clear();
    BAAS baas(&oracle_logger);
    AutoFight fight(&baas);
    fight.d_auto_f.d_fight = BAASConfig(Json{{"conditions", conditions}}, &oracle_logger);
    Json result{{"id", std::move(id)}, {"input", std::move(conditions)}};
    if (!members.empty()) result["members"] = std::move(members);
    try {
        fight._condition_pre_check();
        result["accepted"] = true;
        result["named_order"] = Json::array();
        for (const auto& [name, index] : fight._cond_name_idx_map) result["named_order"].push_back({name, index});
    } catch (const std::exception& error) {
        result["accepted"] = false;
        result["first_failure"] = first_failure(oracle_logger.errors, error);
    }
    return result;
}

Json axis_case(const std::filesystem::path& root, const std::string& relative) {
    std::ifstream stream(root / relative);
    Json workflow = Json::parse(stream);
    oracle_logger.errors.clear();
    BAAS baas(&oracle_logger);
    AutoFight fight(&baas);
    const auto& formation = workflow.at("formation");
    configure(fight, formation.at("all_appeared_skills"), formation.value("slot_count", 3));
    fight.d_auto_f.d_fight = BAASConfig(workflow, &oracle_logger);
    Json result{{"path", relative}};
    try {
        fight._condition_pre_check();
        fight._init_all_cond();
        result["accepted"] = true;
        result["conditions"] = fight.all_cond.size();
        result["named_order"] = Json::array();
        for (const auto& [name, index] : fight._cond_name_idx_map) {
            result["named_order"].push_back(name);
            result["snapshots"].push_back(condition_snapshot(*fight.all_cond.at(index)));
        }
    } catch (const std::exception& error) {
        result["accepted"] = false;
        result["first_failure"] = first_failure(oracle_logger.errors, error);
    }
    return result;
}

Json runtime_cases() {
    Json cases = Json::array();
    oracle_logger.errors.clear();
    BAAS baas(&oracle_logger);
    AutoFight fight(&baas);
    configure(fight, {"Mika", "Eimi"}, 3);
    fight.d_auto_f.d_fight = BAASConfig(Json{{"conditions", {
        {"root", {{"type", "and_combined"}, {"and", {"cost"}}}},
        {"cost", {{"type", "cost"}, {"op", "over"}, {"value", 5.0}}},
        {"skill", {{"type", "skill_name"}, {"op", "at_ready"}, {"p", std::uint64_t{1}}, {"name", "Mika"}}},
        {"boss", {{"type", "boss_health"}, {"op", "M_equal"}, {"value", 100.0}}},
        {"time", {{"type", "battle_time"}, {"op", "below"}, {"value", 1000}}},
        {"or", {{"type", "or_combined"}}}
    }}}, &oracle_logger);
    fight._condition_pre_check();
    fight._init_all_cond();
    for (auto& condition : fight.all_cond) condition->reset_state();

    const auto root = fight._cond_name_idx_map.at("root");
    fight.d_auto_f.cost = 4.0;
    const auto first = fight._recursive_cond_j(root);
    fight.d_auto_f.cost = 6.0;
    const auto second = fight._recursive_cond_j(root);
    cases.push_back({{"id", "recursive_and_short_circuit"}, {"first", optional_bool(first)}, {"second", optional_bool(second)},
                     {"checked", fight._cond_checked}});

    const auto skill = fight._cond_name_idx_map.at("skill");
    fight.d_auto_f.skills[1].index = 0;
    fight.d_auto_f.skills[1].is_active = false;
    auto* skill_condition = fight.all_cond.at(skill).get();
    const auto inactive = skill_condition->try_match();
    fight.d_auto_f.skills[1].is_active = true;
    const auto active = skill_condition->try_match();
    skill_condition->set_d_update_flag();
    cases.push_back({{"id", "skill_try_match_and_update"}, {"inactive", optional_bool(inactive)}, {"active", optional_bool(active)},
                     {"mask", fight.d_auto_f.d_updater_mask},
                     {"stop", fight.d_auto_f.stop_when_skill_is_activate.at(0)},
                     {"templates", fight.d_auto_f.each_slot_possible_templates[1]}});

    const auto boss = fight._cond_name_idx_map.at("boss");
    fight.d_auto_f.boss_max_health = 100.0;
    const auto boss_match = fight.all_cond.at(boss)->try_match();
    fight.all_cond.at(boss)->set_d_update_flag();
    cases.push_back({{"id", "boss_try_match_reset_update"}, {"match", optional_bool(boss_match)},
                     {"mask", fight.d_auto_f.d_updater_mask},
                     {"health_flag", fight.d_auto_f.boss_health_update_flag}});

    const auto time = fight._cond_name_idx_map.at("time");
    fight.d_auto_f.fight_left_time_ms = 900;
    const auto time_first = fight.all_cond.at(time)->try_match();
    const auto time_second = fight.all_cond.at(time)->try_match();
    fight.all_cond.at(time)->set_d_update_flag();
    cases.push_back({{"id", "battle_time_first_frame_and_update"}, {"first", optional_bool(time_first)}, {"second", optional_bool(time_second)},
                     {"mask", fight.d_auto_f.d_updater_mask}});
    return cases;
}

}  // namespace

namespace baas { BAASLogger* BAASGlobalLogger = &oracle_logger; }

int main(int argc, char** argv) {
    const std::filesystem::path root = argc > 1 ? argv[1] : ".";
    Json oracle{
        {"base_commit", "167c4e59b21d65cd480fa205d4f9fd124ca8d36c"},
        {"platform", "windows-msvc-x64"},
        {"compiler", _MSC_FULL_VER},
        {"nlohmann", {{"major", NLOHMANN_JSON_VERSION_MAJOR}, {"minor", NLOHMANN_JSON_VERSION_MINOR}, {"patch", NLOHMANN_JSON_VERSION_PATCH}}},
        {"parse_cases", Json::array()},
        {"precheck_cases", Json::array()},
        {"runtime_cases", runtime_cases()},
        {"axis_cases", Json::array()},
        {"unsupported_registry_names", Json::array()},
    };
    auto& cases = oracle["parse_cases"];
    cases.push_back(parse_case("and_snapshot", {{"type", "and_combined"}, {"timeout", -9}, {"desc", "and"}}));
    cases.push_back(parse_case("or_snapshot", {{"type", "or_combined"}, {"and", {"dep", "dep"}}}, Json::array(), 3,
        {{"dep", {{"type", "and_combined"}}}}));
    cases.push_back(parse_case("cost_over", {{"type", "cost"}, {"op", "over"}, {"value", 5.5}}));
    cases.push_back(parse_case("cost_below", {{"type", "cost"}, {"op", "below"}, {"value", 4.5}}));
    cases.push_back(parse_case("cost_in_range", {{"type", "cost"}, {"op", "in_range"}, {"range", {1.25, 2.5}}}));
    cases.push_back(parse_case("cost_increase", {{"type", "cost"}, {"op", "increase"}, {"value", 2.25}}));
    cases.push_back(parse_case("cost_decrease", {{"type", "cost"}, {"op", "decrease"}, {"value", 1.75}}));
    cases.push_back(parse_case("skill_appear", {{"type", "skill_name"}, {"op", "appear"}, {"name", "Mika"}}, {"Mika"}));
    cases.push_back(parse_case("skill_at", {{"type", "skill_name"}, {"op", "at"}, {"p", std::uint64_t{1}}, {"name", "Mika"}}, {"Mika"}));
    cases.push_back(parse_case("skill_appear_ready", {{"type", "skill_name"}, {"op", "appear_ready"}, {"name", "Mika"}}, {"Mika"}));
    cases.push_back(parse_case("skill_at_ready", {{"type", "skill_name"}, {"op", "at_ready"}, {"p", std::uint64_t{2}}, {"name", "Mika"}}, {"Mika"}));
    cases.push_back(parse_case("boss_C_over", {{"type", "boss_health"}, {"op", "C_over"}, {"value", 90.5}}));
    cases.push_back(parse_case("boss_C_below", {{"type", "boss_health"}, {"op", "C_below"}, {"value", 80.5}}));
    cases.push_back(parse_case("boss_C_in_range", {{"type", "boss_health"}, {"op", "C_in_range"}, {"range", {25.0, 75.0}}}));
    cases.push_back(parse_case("boss_C_increase", {{"type", "boss_health"}, {"op", "C_increase"}, {"value", 10.25}}));
    cases.push_back(parse_case("boss_C_decrease", {{"type", "boss_health"}, {"op", "C_decrease"}, {"value", 12.5}}));
    cases.push_back(parse_case("boss_M_equal", {{"type", "boss_health"}, {"op", "M_equal"}, {"value", 12500000.0}}));
    cases.push_back(parse_case("battle_over", {{"type", "battle_time"}, {"op", "over"}, {"value", 175500}}));
    cases.push_back(parse_case("battle_below", {{"type", "battle_time"}, {"op", "below"}, {"value", 175500}}));
    cases.push_back(parse_case("battle_in_range", {{"type", "battle_time"}, {"op", "in_range"}, {"range", {1000, 2000}}}));
    cases.push_back(parse_case("battle_increase", {{"type", "battle_time"}, {"op", "increase"}, {"value", 500}}));
    cases.push_back(parse_case("battle_decrease", {{"type", "battle_time"}, {"op", "decrease"}, {"value", 250}}));
    cases.push_back(parse_case("common_wrong_kind_fallback", {{"type", "cost"}, {"op", "over"}, {"value", 5},
        {"timeout", "later"}, {"desc", 9}, {"and", 7}, {"or", {"x", 9}}}));
    cases.push_back(parse_case("missing_op", {{"type", "cost"}, {"value", 1}}));
    cases.push_back(parse_case("wrong_op_kind", {{"type", "cost"}, {"op", 9}, {"value", 1}}));
    cases.push_back(parse_case("unknown_op", {{"type", "cost"}, {"op", "unknown"}, {"value", 1}}));
    cases.push_back(parse_case("missing_value", {{"type", "cost"}, {"op", "over"}}));
    cases.push_back(parse_case("wrong_value_kind", {{"type", "cost"}, {"op", "over"}, {"value", "5"}}));
    cases.push_back(parse_case("bad_range_size", {{"type", "cost"}, {"op", "in_range"}, {"range", {1}}}));
    cases.push_back(parse_case("bad_range_element", {{"type", "battle_time"}, {"op", "in_range"}, {"range", {1, "2"}}}));
    cases.push_back(parse_case("skill_p_first_failure", {{"type", "skill_name"}, {"op", "at"}, {"p", "bad"}, {"name", 9}}, {"Mika"}));
    cases.push_back(parse_case("skill_p_range", {{"type", "skill_name"}, {"op", "at"}, {"p", std::uint64_t{3}}, {"name", "Mika"}}, {"Mika"}, 3));
    cases.push_back(parse_case("skill_missing_resource", {{"type", "skill_name"}, {"op", "appear"}, {"name", "Unknown"}}, {"Mika"}));
    cases.push_back(parse_case("skill_zero_slots_unsigned_underflow", {{"type", "skill_name"}, {"op", "at"},
        {"p", std::numeric_limits<std::uint64_t>::max()}, {"name", "Mika"}}, {"Mika"}, 0));
    cases.push_back(parse_case("skill_zero_slots_resource_first_failure", {{"type", "skill_name"}, {"op", "at_ready"},
        {"p", std::numeric_limits<std::uint64_t>::max()}, {"name", "Unknown"}}, {"Mika"}, 0));
    cases.push_back(parse_case("battle_uint64_narrow", Json::parse(R"({"type":"battle_time","op":"below","value":4294967297})")));
    cases.push_back(parse_case("timeout_uint64_narrow", Json::parse(R"({"type":"cost","op":"over","value":1,"timeout":9223372036854775808})")));
    cases.push_back(parse_case("battle_float_int32_max", {{"type", "battle_time"}, {"op", "below"}, {"value", 2147483647.0}}));
    cases.push_back(parse_case("battle_float_int32_min", {{"type", "battle_time"}, {"op", "below"}, {"value", -2147483648.0}}));
    cases.push_back(parse_case("battle_float_int32_positive_oob", {{"type", "battle_time"}, {"op", "below"}, {"value", 2147483648.0}}));
    cases.push_back(parse_case("battle_float_int32_negative_oob", {{"type", "battle_time"}, {"op", "below"}, {"value", -2147483649.0}}));
    cases.push_back(parse_case("battle_float_int32_large_oob", {{"type", "battle_time"}, {"op", "below"}, {"value", 1.0e100}}));
    cases.push_back(parse_case("timeout_float_int64_inside", {{"type", "cost"}, {"op", "over"}, {"value", 1}, {"timeout", 9223372036854774784.0}}));
    cases.push_back(parse_case("timeout_float_int64_min", {{"type", "cost"}, {"op", "over"}, {"value", 1}, {"timeout", -9223372036854775808.0}}));
    cases.push_back(parse_case("timeout_float_int64_positive_oob", {{"type", "cost"}, {"op", "over"}, {"value", 1}, {"timeout", 9223372036854775808.0}}));
    cases.push_back(parse_case("timeout_float_int64_negative_oob", {{"type", "cost"}, {"op", "over"}, {"value", 1}, {"timeout", -9223372036854777856.0}}));
    cases.push_back(parse_case("timeout_float_int64_large_oob", {{"type", "cost"}, {"op", "over"}, {"value", 1}, {"timeout", 1.0e100}}));

    oracle["precheck_cases"].push_back(precheck_case("all_object_shape_before_definition", {
        {"earlier_bad_definition", {{"type", "cost"}, {"op", "unknown"}}},
        {"later_bad_shape", Json::array()}}));
    const Json named_order_members = Json::array({
        {{"name", "z"}, {"value", {{"type", "and_combined"}}}},
        {{"name", "a"}, {"value", {{"type", "or_combined"}}}},
    });
    Json named_order_conditions = Json::object();
    for (const auto& member : named_order_members) {
        named_order_conditions[member.at("name").get<std::string>()] = member.at("value");
    }
    oracle["precheck_cases"].push_back(precheck_case(
        "named_order", std::move(named_order_conditions), named_order_members));
    for (const auto& name : {"skill_cost", "acc_phase", "auto_state"}) {
        if (BaseCondition::cond_type_map.contains(name)) oracle["unsupported_registry_names"].push_back(name);
    }
    for (const auto& path : {"apps/BAAS/resource/auto_fight_workflow/2025_5_15_ins_k_k_m_e_h_f_p1.json",
                             "apps/BAAS/resource/auto_fight_workflow/Special-Task-L_Aris_Maid.json",
                             "apps/BAAS/resource/auto_fight_workflow/test.json"}) {
        oracle["axis_cases"].push_back(axis_case(root, path));
    }
    std::cout << oracle.dump(2) << '\n';
}
