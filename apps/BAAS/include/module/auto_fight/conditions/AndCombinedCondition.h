#ifndef BAAS_CPP_MODULE_AUTO_FIGHT_CONDITIONS_ANDCOMBINEDCONDITION_H_
#define BAAS_CPP_MODULE_AUTO_FIGHT_CONDITIONS_ANDCOMBINEDCONDITION_H_

#include <optional>

#include "module/auto_fight/conditions/BaseCondition.h"
#include "module/auto_fight/workflow/ConditionConfig.h"

BAAS_NAMESPACE_BEGIN

class AndCombinedCondition : public BaseCondition {
public:
    AndCombinedCondition(
            const ConditionConfig& config,
            const ConditionIndex& indices = {}
    );

    void reset_state() override;

    void display(const ConditionLogCallback& log) const noexcept override;

    void set_d_update_flag(UpdaterScheduleFlags& flags) const override;

    std::optional<bool> try_match(const BattleSnapshot& snapshot) override;
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_MODULE_AUTO_FIGHT_CONDITIONS_ANDCOMBINEDCONDITION_H_
