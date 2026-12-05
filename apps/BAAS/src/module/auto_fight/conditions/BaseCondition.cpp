#include "module/auto_fight/conditions/BaseCondition.h"

#include <optional>
#include <stdexcept>
#include <string>

BAAS_NAMESPACE_BEGIN

BaseCondition::BaseCondition(
        const ConditionConfig& config,
        const ConditionIndex& indices
)
    : timeout(config.timeout),
      type(config.type),
      desc(config.desc)
{
    for (const auto& name : config.and_conditions) {
        and_conditions.push_back(indices.at(name));
    }
    for (const auto& name : config.or_conditions) {
        or_conditions.push_back(indices.at(name));
    }
}

std::optional<bool> BaseCondition::try_match(const BattleSnapshot&)
{
    throw std::logic_error("BaseCondition::try_match should not be called directly.");
}

void BaseCondition::reset_state()
{
    throw std::logic_error("BaseCondition::reset_state should not be called directly.");
}

void BaseCondition::display(const ConditionLogCallback&) const noexcept
{
}

void BaseCondition::set_d_update_flag(UpdaterScheduleFlags&) const
{
    throw std::logic_error("BaseCondition::set_d_update_flag should not be called directly.");
}

void BaseCondition::_display_basic_info(const ConditionLogCallback& log) const noexcept
{
    if (!log) {
        return;
    }
    log("Type    : " + std::string(wire_name(type)));
    log("Timeout : " + std::to_string(timeout));
    if (has_and_cond()) {
        log("A C Cnt : " + std::to_string(and_conditions.size()));
    }
    if (has_or_cond()) {
        log("O C Cnt : " + std::to_string(or_conditions.size()));
    }
    if (!desc.empty()) {
        log("Desc    : " + desc);
    }
}

BAAS_NAMESPACE_END
