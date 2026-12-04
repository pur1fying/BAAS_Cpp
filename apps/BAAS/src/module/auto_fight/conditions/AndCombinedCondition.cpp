#include "module/auto_fight/conditions/AndCombinedCondition.h"

#include <optional>

BAAS_NAMESPACE_BEGIN

AndCombinedCondition::AndCombinedCondition(
        const ConditionConfig& config,
        const ConditionIndex& indices
)
    : BaseCondition(config, indices)
{
    type = A_COMBINED;
}

void AndCombinedCondition::reset_state()
{
}

void AndCombinedCondition::display(const ConditionLogCallback& log) const noexcept
{
    _display_basic_info(log);
}

void AndCombinedCondition::set_d_update_flag(UpdaterScheduleFlags&) const
{
}

std::optional<bool> AndCombinedCondition::try_match(const BattleSnapshot&)
{
    return true;
}

BAAS_NAMESPACE_END
