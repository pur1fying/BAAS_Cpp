#include "module/auto_fight/conditions/OrCombinedCondition.h"

#include <optional>

BAAS_NAMESPACE_BEGIN

OrCombinedCondition::OrCombinedCondition(
        const ConditionConfig& config,
        const ConditionIndex& indices
)
    : BaseCondition(config, indices)
{
    type = O_COMBINED;
}

void OrCombinedCondition::reset_state()
{
}

void OrCombinedCondition::display(const ConditionLogCallback& log) const noexcept
{
    _display_basic_info(log);
}

void OrCombinedCondition::set_d_update_flag(UpdaterScheduleFlags&) const
{
}

std::optional<bool> OrCombinedCondition::try_match(const BattleSnapshot&)
{
    return false;
}

BAAS_NAMESPACE_END
