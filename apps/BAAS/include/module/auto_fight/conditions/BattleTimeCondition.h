#ifndef BAAS_CPP_MODULE_AUTO_FIGHT_CONDITIONS_BATTLETIMECONDITION_H_
#define BAAS_CPP_MODULE_AUTO_FIGHT_CONDITIONS_BATTLETIMECONDITION_H_

#include <optional>
#include <string>

#include "module/auto_fight/conditions/BaseCondition.h"
#include "module/auto_fight/workflow/ConditionConfig.h"

BAAS_NAMESPACE_BEGIN

class BattleTimeCondition : public BaseCondition {
public:
    using Op = NumericConditionOp;
    static constexpr auto OVER = Op::OVER;
    static constexpr auto BELOW = Op::BELOW;
    static constexpr auto IN_RANGE = Op::IN_RANGE;
    static constexpr auto INCREASE = Op::INCREASE;
    static constexpr auto DECREASE = Op::DECREASE;

    BattleTimeCondition(
            const ConditionConfig& config,
            const ConditionIndex& indices = {}
    );

    void reset_state() override;

    void display(const ConditionLogCallback& log) const noexcept override;

    void set_d_update_flag(UpdaterScheduleFlags& flags) const override;

    std::optional<bool> try_match(const BattleSnapshot& snapshot) override;

private:
    Op _op;
    int _value = 0;
    int _range_min = 0;
    int _range_max = 0;
    std::string _time_str;
    std::optional<int> _last_recorded_time;
    int _time_increment = 0;
    bool is_first_frame = true;
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_MODULE_AUTO_FIGHT_CONDITIONS_BATTLETIMECONDITION_H_
