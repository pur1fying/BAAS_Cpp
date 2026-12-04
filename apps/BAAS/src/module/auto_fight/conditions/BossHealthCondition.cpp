#include "module/auto_fight/conditions/BossHealthCondition.h"

#include <optional>
#include <string>

BAAS_NAMESPACE_BEGIN

BossHealthCondition::BossHealthCondition(
        const ConditionConfig& config,
        const ConditionIndex& indices
)
    : BaseCondition(config, indices),
      _op(config.health_op),
      _value(config.value),
      _range_min(config.range_min),
      _range_max(config.range_max)
{
    type = ConditionType::BOSS_HEALTH;
}

std::optional<bool> BossHealthCondition::try_match(const BattleSnapshot& snapshot)
{
    switch (_op) {
        case C_OVER:
        case C_BELOW:
        case C_IN_RANGE:
        case C_INCREASE:
        case C_DECREASE:
            if (!snapshot.boss_current_health.has_value()) {
                return std::nullopt;
            }
            break;
        case M_EQUAL:
            if (!snapshot.boss_max_health.has_value()) {
                return std::nullopt;
            }
            break;
    }

    std::optional<bool> ret = std::nullopt;
    switch (_op) {
        case C_OVER:
            if (snapshot.boss_current_health >= _value) {
                ret = true;
            }
            break;
        case C_BELOW:
            if (snapshot.boss_current_health <= _value) {
                ret = true;
            }
            break;
        case C_IN_RANGE:
            if (snapshot.boss_current_health >= _range_min && snapshot.boss_current_health <= _range_max) {
                ret = true;
            }
            break;
        case C_INCREASE:
            if (_last_recorded_health.has_value() &&
                (static_cast<double>(*snapshot.boss_current_health) > *_last_recorded_health)) {
                _health_increment = _health_increment +
                        (static_cast<double>(*snapshot.boss_current_health) - *_last_recorded_health);
                if (_health_increment >= _value) {
                    ret = true;
                }
            }
            break;
        case C_DECREASE:
            if (_last_recorded_health.has_value() &&
                (static_cast<double>(*snapshot.boss_current_health) < *_last_recorded_health)) {
                _health_increment = _health_increment +
                        (*_last_recorded_health - static_cast<double>(*snapshot.boss_current_health));
                if (_health_increment >= _value) {
                    ret = true;
                }
            }
            break;
        case M_EQUAL:
            if (snapshot.boss_max_health == _value) {
                ret = true;
            }
            break;
    }

    if (snapshot.boss_current_health.has_value()) {
        _last_recorded_health = static_cast<double>(*snapshot.boss_current_health);
    } else {
        _last_recorded_health = std::nullopt;
    }

    return ret;
}

void BossHealthCondition::display(const ConditionLogCallback& log) const noexcept
{
    if (!log) {
        return;
    }
    _display_basic_info(log);
    log("Op      : " + std::string(wire_name(_op)));
    switch (_op) {
        case C_IN_RANGE:
            log("Range   : [ " + std::to_string(_range_min) + ", " + std::to_string(_range_max) + " ]");
            break;
        case C_OVER:
        case C_BELOW:
        case C_INCREASE:
        case C_DECREASE:
        case M_EQUAL:
            log("Value   : " + std::to_string(_value));
            break;
    }
}

void BossHealthCondition::reset_state()
{
    _last_recorded_health = std::nullopt;
    _health_increment = 0.0;
}

void BossHealthCondition::set_d_update_flag(UpdaterScheduleFlags& flags) const
{
    flags.updater_mask |= (1ULL << 1);

    switch (_op) {
        case C_OVER:
        case C_BELOW:
        case C_IN_RANGE:
        case C_INCREASE:
        case C_DECREASE:
            if (flags.boss_health_flags == 0b100) {
                break;
            }
            if (flags.boss_health_flags & 0b001) {
                flags.boss_health_flags = 0b100;
            } else {
                flags.boss_health_flags = 0b010;
            }
            break;
        case M_EQUAL:
            if (flags.boss_health_flags == 0b100) {
                break;
            }
            if (flags.boss_health_flags & 0b010) {
                flags.boss_health_flags = 0b100;
            } else {
                flags.boss_health_flags = 0b001;
            }
            break;
    }
}

BAAS_NAMESPACE_END
