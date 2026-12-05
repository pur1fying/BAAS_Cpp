#ifndef BAAS_CPP_MODULE_AUTO_FIGHT_CONDITIONS_BOSSHEALTHCONDITION_H_
#define BAAS_CPP_MODULE_AUTO_FIGHT_CONDITIONS_BOSSHEALTHCONDITION_H_

#include <optional>

#include "module/auto_fight/conditions/BaseCondition.h"
#include "module/auto_fight/workflow/ConditionConfig.h"

BAAS_NAMESPACE_BEGIN

class BossHealthCondition : public BaseCondition {
public:
    using Op = BossHealthConditionOp;
    static constexpr auto C_OVER = Op::CURRENT_OVER;
    static constexpr auto C_BELOW = Op::CURRENT_BELOW;
    static constexpr auto C_IN_RANGE = Op::CURRENT_IN_RANGE;
    static constexpr auto C_INCREASE = Op::CURRENT_INCREASE;
    static constexpr auto C_DECREASE = Op::CURRENT_DECREASE;
    static constexpr auto M_EQUAL = Op::MAX_EQUAL;

    BossHealthCondition(
            const ConditionConfig& config,
            const ConditionIndex& indices = {}
    );

    void reset_state() override;

    void display(const ConditionLogCallback& log) const noexcept override;

    void set_d_update_flag(UpdaterScheduleFlags& flags) const override;

    std::optional<bool> try_match(const BattleSnapshot& snapshot) override;

private:
    Op _op;
    double _value = 0.0;
    double _range_min = 0.0;
    double _range_max = 0.0;
    std::optional<double> _last_recorded_health;
    double _health_increment = 0.0;
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_MODULE_AUTO_FIGHT_CONDITIONS_BOSSHEALTHCONDITION_H_
