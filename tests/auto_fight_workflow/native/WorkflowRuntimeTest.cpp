#include "module/auto_fight/RuntimeState.h"

#include <cstdint>
#include <iostream>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

#include "module/auto_fight/WorkflowRoute.h"
#include "module/auto_fight/conditions/BattleTimeCondition.h"
#include "module/auto_fight/conditions/condition_runtime_evaluator.h"

namespace {

void require(bool value, const char* message = "Runtime compatibility failure")
{
    if (!value) {
        throw std::runtime_error(message);
    }
}

class FixedCondition : public baas::BaseCondition {
public:
    explicit FixedCondition(std::optional<bool> value) : _value(value)
    {
    }

    std::optional<bool> try_match(const baas::BattleSnapshot&) override
    {
        return _value;
    }

    void reset_state() override
    {
    }

    void set_d_update_flag(baas::UpdaterScheduleFlags&) const override
    {
    }

private:
    std::optional<bool> _value;
};

void test_battle_time_condition()
{
    using namespace baas;

    BattleSnapshot snapshot;
    // Leave snapshot.cost unset to verify BattleTimeCondition never reads cost.
    require(!snapshot.cost.has_value(), "cost remains unset");

    // 1. OVER / BELOW / IN_RANGE without prior reset_state() (verifies constructor init).
    {
        ConditionConfig over_cfg;
        over_cfg.type = ConditionType::BATTLE_TIME;
        over_cfg.numeric_op = NumericConditionOp::OVER;
        over_cfg.time_value = 90000;
        BattleTimeCondition over_cond(over_cfg);

        UpdaterScheduleFlags flags;
        over_cond.set_d_update_flag(flags);
        require((flags.updater_mask & (1ULL << 7)) != 0, "BattleTimeCondition sets bit 7");

        require(!over_cond.try_match(snapshot).has_value(), "null fight_left_time_ms stays pending");
        snapshot.fight_left_time_ms = 85000;
        require(!over_cond.try_match(snapshot).has_value(), "first valid frame arms baseline only");
        snapshot.fight_left_time_ms = 89999;
        require(!over_cond.try_match(snapshot).has_value(), "OVER stays pending below threshold");
        snapshot.fight_left_time_ms = 90000;
        require(over_cond.try_match(snapshot) == true, "OVER matches at threshold");
    }

    {
        ConditionConfig below_cfg;
        below_cfg.type = ConditionType::BATTLE_TIME;
        below_cfg.numeric_op = NumericConditionOp::BELOW;
        below_cfg.time_value = 60000;
        BattleTimeCondition below_cond(below_cfg);

        snapshot.fight_left_time_ms = 65000;
        require(!below_cond.try_match(snapshot).has_value(), "BELOW first frame baseline");
        snapshot.fight_left_time_ms = 61000;
        require(!below_cond.try_match(snapshot).has_value(), "BELOW stays pending above threshold");
        snapshot.fight_left_time_ms = 60000;
        require(below_cond.try_match(snapshot) == true, "BELOW matches at threshold");
    }

    {
        ConditionConfig range_cfg;
        range_cfg.type = ConditionType::BATTLE_TIME;
        range_cfg.numeric_op = NumericConditionOp::IN_RANGE;
        range_cfg.time_range_min = 30000;
        range_cfg.time_range_max = 40000;
        BattleTimeCondition range_cond(range_cfg);

        snapshot.fight_left_time_ms = 50000;
        require(!range_cond.try_match(snapshot).has_value(), "IN_RANGE first frame baseline");
        snapshot.fight_left_time_ms = 45000;
        require(!range_cond.try_match(snapshot).has_value(), "IN_RANGE outside high bound");
        snapshot.fight_left_time_ms = 35000;
        require(range_cond.try_match(snapshot) == true, "IN_RANGE matches inside bounds");
    }

    // 2. Monotonic INCREASE accumulation + dip immunity + reset_state().
    {
        ConditionConfig inc_cfg;
        inc_cfg.type = ConditionType::BATTLE_TIME;
        inc_cfg.numeric_op = NumericConditionOp::INCREASE;
        inc_cfg.time_value = 1000;
        BattleTimeCondition inc_cond(inc_cfg);

        snapshot.fight_left_time_ms = 10000;
        require(!inc_cond.try_match(snapshot).has_value(), "INCREASE baseline");
        snapshot.fight_left_time_ms = 10400; // +400 (total 400)
        require(!inc_cond.try_match(snapshot).has_value(), "INCREASE partial +400");
        snapshot.fight_left_time_ms = 10200; // dip (-200 ignored, _last_recorded_time -> 10200)
        require(!inc_cond.try_match(snapshot).has_value(), "INCREASE dip ignored");
        snapshot.fight_left_time_ms = 10700; // +500 (total 900 < 1000)
        require(!inc_cond.try_match(snapshot).has_value(), "INCREASE total 900 still pending");
        snapshot.fight_left_time_ms = 10850; // +150 (total 1050 >= 1000)
        require(inc_cond.try_match(snapshot) == true, "INCREASE reaches threshold");

        inc_cond.reset_state();
        snapshot.fight_left_time_ms = 20000;
        require(!inc_cond.try_match(snapshot).has_value(), "INCREASE reset re-arms first frame");
        snapshot.fight_left_time_ms = 20500;
        require(!inc_cond.try_match(snapshot).has_value(), "INCREASE reset cleared old increment");
    }

    // 3. Monotonic DECREASE countdown accumulation + jitter immunity (with cost == nullopt).
    {
        ConditionConfig dec_cfg;
        dec_cfg.type = ConditionType::BATTLE_TIME;
        dec_cfg.numeric_op = NumericConditionOp::DECREASE;
        dec_cfg.time_value = 1200;
        BattleTimeCondition dec_cond(dec_cfg);

        snapshot.fight_left_time_ms = 120000;
        require(!dec_cond.try_match(snapshot).has_value(), "DECREASE baseline");
        snapshot.fight_left_time_ms = 119400; // -600 (total 600)
        require(!dec_cond.try_match(snapshot).has_value(), "DECREASE partial 600");
        snapshot.fight_left_time_ms = 119600; // OCR upward jitter ignored (_last -> 119600)
        require(!dec_cond.try_match(snapshot).has_value(), "DECREASE upward jitter ignored");
        snapshot.fight_left_time_ms = 119100; // -500 (total 1100 < 1200)
        require(!dec_cond.try_match(snapshot).has_value(), "DECREASE total 1100 still pending");
        snapshot.fight_left_time_ms = 118950; // -150 (total 1250 >= 1200)
        require(dec_cond.try_match(snapshot) == true, "DECREASE reaches countdown threshold");
    }
}

} // namespace

int main()
{
    using namespace baas;
    StateConfig config;
    config.action = "act";
    config.transitions = {TransitionConfig{"c2", "end"}, TransitionConfig{"c1", "start"}};
    config.default_transition = "end";
    config.action_fail_transition = "end";
    const state_info state("start", config, {{"act", 0}}, {{"c1", 0}, {"c2", 1}},
            {{"end", 0}, {"start", 1}});
    require(state.act_id == 0 && state.default_trans == 0 && state.act_fail_trans == 0,
            "action_fail_transition bound on state_info");
    require(state.transitions.size() == 2 && state.transitions[0].cond_idx == 1 &&
            state.transitions[0].next_sta_idx == 0 && state.transitions[1].next_sta_idx == 1);

    StateConfig no_fail_cfg;
    const state_info no_fail_state("idle", no_fail_cfg, {}, {}, {{"idle", 0}});
    require(!no_fail_state.act_fail_trans.has_value(), "unset action_fail_transition remains nullopt");

    const auto route = select_baas_workflow_route(state.transitions,
            [](const trans_info& item) { return item.cond_idx; },
            [](const trans_info& item) { return item.next_sta_idx; },
            [](std::uint64_t) { return WorkflowConditionResult::SATISFIED; });
    require(route.condition_transition == 0 && route.transition_index == 0);
    const auto second_route = select_baas_workflow_route(state.transitions,
            [](const trans_info& item) { return item.cond_idx; },
            [](const trans_info& item) { return item.next_sta_idx; },
            [](std::uint64_t cond_idx) {
                return cond_idx == 0 ? WorkflowConditionResult::SATISFIED : WorkflowConditionResult::DISSATISFIED;
            });
    require(second_route.condition_transition == 1 && second_route.transition_index == 1);
    const auto pending = select_baas_workflow_route(state.transitions,
            [](const trans_info& item) { return item.cond_idx; },
            [](const trans_info& item) { return item.next_sta_idx; },
            [](std::uint64_t) { return WorkflowConditionResult::PENDING; });
    require(!pending.condition_transition && !pending.transition_index && !pending.all_conditions_dissatisfied);

    std::vector<std::unique_ptr<BaseCondition>> conditions;
    conditions.push_back(std::make_unique<FixedCondition>(true));
    conditions.push_back(std::make_unique<FixedCondition>(false));
    conditions[0]->set_and_cond({1});
    std::vector<std::optional<bool>> matched(2), self_matched(2);
    std::vector<bool> checked(2);
    require(evaluate_baas_condition_recursive(conditions, 0, matched, self_matched, checked) == false);
    // Preserve the old evaluator's observed caching assignment, not a repaired policy.
    require(self_matched[1] == true);

    test_battle_time_condition();

    std::cout << "Production state binding, BattleTimeCondition, transition order and recursive evaluation passed.\n";
    return 0;
}
