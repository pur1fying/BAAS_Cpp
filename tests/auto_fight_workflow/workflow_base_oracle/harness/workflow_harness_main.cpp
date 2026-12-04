#include "workflow_harness_prelude.h"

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
    for (const auto& candidate : {"action_fail_transition", "default_transition", "start_state", "transitions",
                                  "condition", "next", "action", "single transition", "single state", "states"}) {
        if (joined.find("[ " + std::string{candidate} + " ]") != std::string::npos) {
            field = candidate == std::string{"single state"} ? "state" :
                    candidate == std::string{"single transition"} ? "transition" : candidate;
            break;
        }
    }
    std::string code = dynamic_cast<const TypeError*>(&error) || joined.find("must be") != std::string::npos
        ? "FIELD_KIND" : "FIELD_VALUE";
    if (joined.find("Undefined") != std::string::npos) code = "REFERENCE_NOT_FOUND";
    else if (joined.find("must contain") != std::string::npos || joined.find("not found") != std::string::npos ||
             joined.find("Not Found") != std::string::npos) code = "FIELD_REQUIRED";
    return {{"code", code}, {"category", exception_name(error)}, {"field", field},
            {"legacy_exception", exception_name(error)}, {"legacy_logs", logs}};
}

void annotate_first_failure(Json& result, std::string owner, Json element_id, std::string location) {
    if (result.at("accepted").get<bool>()) return;
    result["first_failure"]["owner"] = std::move(owner);
    result["first_failure"]["element_id"] = std::move(element_id);
    result["first_failure"]["location"] = std::move(location);
}

void seed_symbols(AutoFight& fight, const Json& workflow) {
    std::uint64_t index = 0;
    if (workflow.contains("actions") && workflow["actions"].is_object())
        for (const auto& [name, unused] : workflow["actions"].items()) { (void)unused; fight._actions->actions[name] = index++; }
    index = 0;
    if (workflow.contains("conditions") && workflow["conditions"].is_object())
        for (const auto& [name, unused] : workflow["conditions"].items()) { (void)unused; fight._cond_name_idx_map[name] = index++; }
}

Json state_snapshot(const AutoFight& fight) {
    Json result = Json::array();
    for (const auto& state : fight.all_states) {
        Json transitions = Json::array();
        for (const auto& transition : state.transitions) transitions.push_back({transition.cond_idx, transition.next_sta_idx});
        result.push_back({{"name", state.name}, {"action", state.act_id ? Json(*state.act_id) : Json(nullptr)},
                          {"transitions", transitions},
                          {"default", state.default_trans ? Json(*state.default_trans) : Json(nullptr)},
                          {"action_fail", state.act_fail_trans ? Json(*state.act_fail_trans) : Json(nullptr)},
                          {"desc", state.desc}});
    }
    return result;
}

Json parse_case(std::string id, Json workflow, std::string owner = "Workflow",
                Json element_id = nullptr, std::string location = {}) {
    oracle_logger.errors.clear();
    BAAS baas(&oracle_logger);
    AutoFight fight(&baas);
    fight.d_auto_f.d_fight = BAASConfig(workflow, &oracle_logger);
    seed_symbols(fight, workflow);
    Json result{{"id", std::move(id)}, {"input", workflow}};
    try {
        fight._state_pre_check();
        fight._init_all_state();
        result["accepted"] = true;
        result["start_index"] = fight._curr_state_idx;
        result["state_order"] = Json::array();
        for (const auto& [name, index] : fight._state_name_idx_map) result["state_order"].push_back({name, index});
        result["states"] = state_snapshot(fight);
    } catch (const std::exception& error) {
        result["accepted"] = false;
        result["first_failure"] = first_failure(oracle_logger.errors, error);
        annotate_first_failure(result, std::move(owner), std::move(element_id),
                               location.empty() ? result["first_failure"]["field"].get<std::string>()
                                                : std::move(location));
    }
    return result;
}

Json transition_cases() {
    Json result = Json::array();
    BAAS baas(&oracle_logger);
    AutoFight fight(&baas);
    fight.all_states = {{std::nullopt, {{0, 10}, {1, 11}}, 12, std::nullopt, "", "start"}};
    fight._cond_is_matched_recorder = {true, true};
    fight._cond_checked = {false, false};
    fight.recursive_results = {true, true};
    fight._state_cond_j();
    result.push_back({{"id", "first_satisfied_transition_wins"},
                      {"transitions", {{0, 10}, {1, 11}}}, {"default_transition", 12},
                      {"condition_results", {"satisfied", "satisfied"}},
                      {"all_dissatisfied", fight._state_flg_all_trans_cond_dissatisfied},
                      {"selected", *fight._state_trans_next_state_idx}});
    fight._state_trans_next_state_idx.reset();
    fight._cond_is_matched_recorder = {false, false};
    fight._state_cond_j();
    result.push_back({{"id", "all_dissatisfied_then_default"},
                      {"transitions", {{0, 10}, {1, 11}}}, {"default_transition", 12},
                      {"condition_results", {"dissatisfied", "dissatisfied"}}, {"condition_selected", nullptr},
                      {"all_dissatisfied", fight._state_flg_all_trans_cond_dissatisfied},
                      {"default_taken", fight._try_default_trans()}, {"selected", *fight._state_trans_next_state_idx}});
    return result;
}

const Json& find_axis(const Json& oracle, const std::string& relative) {
    for (const auto& value : oracle.at("axis_cases"))
        if (value.at("path") == relative) return value;
    throw std::runtime_error("upstream axis oracle missing " + relative);
}

Json top_level_snapshot(const Json& workflow) {
    Json extensions = workflow;
    for (const auto* field : {"battle_type", "formation", "actions", "conditions", "states", "start_state"})
        extensions.erase(field);
    Json formation_extensions = workflow.at("formation");
    formation_extensions.erase("all_appeared_skills");
    formation_extensions.erase("slot_count");
    return {
        {"battle_type_provided", workflow.contains("battle_type")},
        {"battle_type_wire", workflow.contains("battle_type") ? workflow.at("battle_type") : Json(nullptr)},
        {"all_appeared_skills", workflow.at("formation").at("all_appeared_skills")},
        {"slot_count_provided", workflow.at("formation").contains("slot_count")},
        {"slot_count_wire", workflow.at("formation").contains("slot_count")
                                ? workflow.at("formation").at("slot_count") : Json(nullptr)},
        {"formation_extensions", std::move(formation_extensions)},
        {"extensions", std::move(extensions)},
    };
}

Json axis_case(const std::filesystem::path& root, const std::string& relative,
               const Json& action_oracle, const Json& condition_oracle) {
    std::ifstream stream(root / relative);
    Json workflow = Json::parse(stream);
    Json result = parse_case(relative, workflow);
    const auto& action = find_axis(action_oracle, relative);
    const auto& condition = find_axis(condition_oracle, relative);
    result["id"] = relative;
    result["action_snapshot"] = action;
    result["condition_snapshot"] = condition;
    result["top_level_snapshot"] = top_level_snapshot(workflow);
    if (!action.at("accepted").get<bool>()) {
        result["accepted"] = false;
        result["first_failure"] = action.at("first_failure");
        result["first_failure"]["category"] = result["first_failure"].at("legacy_exception");
        annotate_first_failure(result, "Workflow", nullptr, "actions");
        result.erase("start_index");
        result.erase("state_order");
        result.erase("states");
    } else if (!condition.at("accepted").get<bool>()) {
        result["accepted"] = false;
        result["first_failure"] = condition.at("first_failure");
        result["first_failure"]["category"] = result["first_failure"].at("legacy_exception");
        annotate_first_failure(result, "Workflow", nullptr, "conditions");
        result.erase("start_index");
        result.erase("state_order");
        result.erase("states");
    }
    result.erase("input");
    result["path"] = relative;
    return result;
}
}  // namespace

namespace baas { BAASLogger* BAASGlobalLogger = &oracle_logger; }

int main(int argc, char** argv) {
    const std::filesystem::path root = argc > 1 ? argv[1] : ".";
    std::ifstream action_stream(root / "tests/auto_fight_workflow/base_oracle/base-386f4379-action-oracle.json");
    std::ifstream condition_stream(root / "tests/auto_fight_workflow/condition_base_oracle/base-167c4e5-condition-oracle.json");
    const Json action_oracle = Json::parse(action_stream);
    const Json condition_oracle = Json::parse(condition_stream);
    const Json base = {{"battle_type", "normal"}, {"formation", {{"all_appeared_skills", Json::array()}, {"slot_count", 0}}},
                       {"actions", Json::object()}, {"conditions", Json::object()}};
    auto workflow = [&](Json states, Json start = "start") { Json value = base; value["states"] = std::move(states); value["start_state"] = std::move(start); return value; };
    auto with = [](Json value, Json members) { value.update(members); return value; };
    Json oracle{{"base_commit", "14070d5a79b82fb6fd8ec6a6539fef371e9b6aed"},
                {"platform", "windows-msvc-x64"}, {"compiler", _MSC_FULL_VER},
                {"upstream_oracles", {{"action_output_sha256", "59ceaa593c8f59bed590b7d54eb1a62dc415298ac6c309ae01b6e56eecfd6321"},
                                      {"condition_output_sha256", "5dd842bbed22227b60f970c6503d1db51b5d60e332f86d1e4161dc79f7170dce"}}},
                {"state_cases", Json::array()}, {"transition_cases", transition_cases()}, {"axis_cases", Json::array()}};
    auto& cases = oracle["state_cases"];
    cases.push_back(parse_case("minimal_terminal", workflow({{"start", Json::object()}})));
    cases.push_back(parse_case("ordered_all_ports", with(workflow({{"start", {{"action", "act"}, {"transitions", {{{"condition", "c2"}, {"next", "end"}}, {{"condition", "c1"}, {"next", "start"}}}}, {"default_transition", "end"}, {"action_fail_transition", "end"}, {"desc", "x"}}}, {"end", Json::object()}}), {{"actions", {{"act", Json::array()}}}, {"conditions", {{"c1", {{"type", "and_combined"}}}, {"c2", {{"type", "or_combined"}}}}}})));
    cases.push_back(parse_case("missing_states", base, "Workflow", nullptr, "states"));
    cases.push_back(parse_case("states_wrong_kind", with(base, {{"states", Json::array()}, {"start_state", "start"}}),
                               "Workflow", nullptr, "states"));
    cases.push_back(parse_case("state_wrong_kind", workflow({{"start", 1}}), "State", "state:0", "state"));
    cases.push_back(parse_case("missing_start_precedes_bad_state", with(base, {{"states", {{"start", {{"transitions", 1}}}}}}),
                               "Workflow", nullptr, "start_state"));
    cases.push_back(parse_case("undefined_start_precedes_bad_state", workflow({{"start", {{"transitions", 1}}}}, "missing"),
                               "Workflow", nullptr, "start_state"));
    cases.push_back(parse_case("action_fail_validated_but_unassigned", workflow({{"start", {{"action_fail_transition", "recovery"}}}, {"recovery", Json::object()}})));
    cases.push_back(parse_case("undefined_action_fail", workflow({{"start", {{"action_fail_transition", "missing"}}}}),
                               "State", "state:0", "action_fail_transition"));
    cases.push_back(parse_case("transition_condition_first_error", workflow({{"start", {{"transitions", {{{"condition", "missing"}}}}}}}),
                               "Transition", "transition:state:0:0", "transitions[0].condition"));
    cases.push_back(parse_case("transition_next_after_condition", with(workflow({{"start", {{"transitions", {{{"condition", "ok"}}}}}}}), {{"conditions", {{"ok", {{"type", "and_combined"}}}}}}),
                               "Transition", "transition:state:0:0", "transitions[0].next"));
    cases.push_back(parse_case("default_after_transitions", workflow({{"start", {{"transitions", 1}, {"default_transition", 2}}}}),
                               "State", "state:0", "transitions"));
    for (const auto& relative : {"apps/BAAS/resource/auto_fight_workflow/2025_5_15_ins_k_k_m_e_h_f_p1.json",
                                 "apps/BAAS/resource/auto_fight_workflow/Special-Task-L_Aris_Maid.json",
                                 "apps/BAAS/resource/auto_fight_workflow/test.json"})
        oracle["axis_cases"].push_back(axis_case(root, relative, action_oracle, condition_oracle));
    std::cout << oracle.dump(2) << '\n';
}
