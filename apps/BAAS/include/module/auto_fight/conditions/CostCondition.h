#ifndef BAAS_CPP_MODULE_AUTO_FIGHT_CONDITIONS_COSTCONDITION_H_
#define BAAS_CPP_MODULE_AUTO_FIGHT_CONDITIONS_COSTCONDITION_H_

#include <optional>

#include "module/auto_fight/conditions/BaseCondition.h"
#include "module/auto_fight/workflow/ConditionConfig.h"

BAAS_NAMESPACE_BEGIN

class CostCondition : public BaseCondition {
public:
    using Op = NumericConditionOp;
    static constexpr auto OVER = Op::OVER;
    static constexpr auto BELOW = Op::BELOW;
    static constexpr auto IN_RANGE = Op::IN_RANGE;
    static constexpr auto INCREASE = Op::INCREASE;
    static constexpr auto DECREASE = Op::DECREASE;

    CostCondition(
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
    std::optional<double> _last_recorded_cost;
    double _cost_increment = 0.0;
    bool is_first_frame = true;
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_MODULE_AUTO_FIGHT_CONDITIONS_COSTCONDITION_H_
