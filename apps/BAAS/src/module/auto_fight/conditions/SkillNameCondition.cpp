#include "module/auto_fight/conditions/SkillNameCondition.h"

#include <algorithm>
#include <optional>
#include <string>
#include <vector>

BAAS_NAMESPACE_BEGIN

SkillNameCondition::SkillNameCondition(
        const ConditionConfig& config,
        const SkillIndexMap& skill_indices,
        const ConditionIndex& indices
)
    : BaseCondition(config, indices),
      _op(config.skill_op),
      _skill_name(config.skill_name),
      _skill_idx(static_cast<std::uint64_t>(skill_indices.at(config.skill_name))),
      _p(config.position)
{
    type = SKILL_NAME;
}

void SkillNameCondition::reset_state()
{
}

void SkillNameCondition::display(const ConditionLogCallback& log) const noexcept
{
    if (!log) {
        return;
    }
    _display_basic_info(log);
    log("Op      : " + std::string(wire_name(_op)));
    switch (_op) {
        case AT_READY:
        case AT:
            log("P       : " + std::to_string(_p));
            [[fallthrough]];
        case APPEAR_READY:
        case APPEAR:
            log("Name    : " + _skill_name);
            break;
    }
}

void SkillNameCondition::set_d_update_flag(UpdaterScheduleFlags& flags) const
{
    flags.updater_mask |= (1ULL << 2);
    const int skill_idx = static_cast<int>(_skill_idx);

    switch (_op) {
        case AT_READY:
            flags.stop_when_skill_is_activate[skill_idx] = true;
            [[fallthrough]];
        case AT: {
            std::vector<int>& v = flags.each_slot_possible_templates[_p];
            if (std::find(v.begin(), v.end(), skill_idx) == v.end()) {
                v.push_back(skill_idx);
            }
            break;
        }
        case APPEAR_READY:
            flags.stop_when_skill_is_activate[skill_idx] = true;
            [[fallthrough]];
        case APPEAR: {
            for (auto& v : flags.each_slot_possible_templates) {
                if (std::find(v.begin(), v.end(), skill_idx) == v.end()) {
                    v.push_back(skill_idx);
                }
            }
            break;
        }
    }
}

std::optional<bool> SkillNameCondition::try_match(const BattleSnapshot& snapshot)
{
    const int expected_idx = static_cast<int>(_skill_idx);
    switch (_op) {
        case AT: {
            if (!snapshot.skills[_p].index.has_value()) {
                return std::nullopt;
            }
            return snapshot.skills[_p].index.value() == expected_idx;
        }
        case APPEAR: {
            bool all_dissatisfied = true;
            for (int i = 0; i < snapshot.slot_count; ++i) {
                if (!snapshot.skills[i].index.has_value()) {
                    all_dissatisfied = false;
                    continue;
                }
                if (snapshot.skills[i].index.value() == expected_idx) {
                    return true;
                }
            }
            if (all_dissatisfied) {
                return false;
            }
            return std::nullopt;
        }
        case AT_READY: {
            if (!snapshot.skills[_p].index.has_value() || !snapshot.skills[_p].is_active.has_value()) {
                return std::nullopt;
            }
            if (snapshot.skills[_p].index.value() != expected_idx) {
                return false;
            }
            if (!snapshot.skills[_p].is_active.value()) {
                return std::nullopt;
            }
            return true;
        }
        case APPEAR_READY: {
            bool all_dissatisfied = true;
            for (int i = 0; i < snapshot.slot_count; ++i) {
                if (!snapshot.skills[i].index.has_value() || !snapshot.skills[i].is_active.has_value()) {
                    all_dissatisfied = false;
                    continue;
                }
                if (snapshot.skills[i].index.value() == expected_idx) {
                    if (!snapshot.skills[i].is_active.value()) {
                        return std::nullopt;
                    }
                    return true;
                }
            }
            if (all_dissatisfied) {
                return false;
            }
            return std::nullopt;
        }
    }
    return std::nullopt;
}

BAAS_NAMESPACE_END
