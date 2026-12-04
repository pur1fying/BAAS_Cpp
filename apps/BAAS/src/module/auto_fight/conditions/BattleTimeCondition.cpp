#include "module/auto_fight/conditions/BattleTimeCondition.h"

#include <format>
#include <optional>
#include <string>

BAAS_NAMESPACE_BEGIN

namespace {

std::string format_battle_time_ms(int milliseconds)
{
    const int minutes = milliseconds / (60 * 1000);
    const int seconds = (milliseconds % (60 * 1000)) / 1000;
    const int rem_ms = milliseconds % 1000;
    return std::format("{:02}:{:02}.{:03}", minutes, seconds, rem_ms);
}

} // namespace

BattleTimeCondition::BattleTimeCondition(
        const ConditionConfig& config,
        const ConditionIndex& indices
)
    : BaseCondition(config, indices)
{
    type = BATTLE_TIME;
    _op = config.numeric_op;
    _value = config.time_value;
    _range_min = config.time_range_min;
    _range_max = config.time_range_max;
    if (_op == IN_RANGE) {
        _time_str = format_battle_time_ms(_range_min) + " - " + format_battle_time_ms(_range_max);
    } else {
        _time_str = format_battle_time_ms(_value);
    }
}

std::optional<bool> BattleTimeCondition::try_match(const BattleSnapshot& snapshot)
{
    if (!snapshot.fight_left_time_ms.has_value()) {
        return std::nullopt;
    }
    if (is_first_frame) {
        _last_recorded_time = snapshot.fight_left_time_ms;
        is_first_frame = false;
        return std::nullopt;
    }

    std::optional<bool> ret;
    switch (_op) {
        case OVER:
            if (snapshot.fight_left_time_ms >= _value) {
                ret = true;
            }
            break;
        case BELOW:
            if (snapshot.fight_left_time_ms <= _value) {
                ret = true;
            }
            break;
        case IN_RANGE:
            if (snapshot.fight_left_time_ms >= _range_min && snapshot.fight_left_time_ms <= _range_max) {
                ret = true;
            }
            break;
        case INCREASE:
            if (_last_recorded_time.has_value() &&
                (snapshot.fight_left_time_ms.value() > snapshot.fight_left_time_ms.value())) {
                _time_increment = _time_increment +
                        (snapshot.fight_left_time_ms.value() - snapshot.fight_left_time_ms.value());
                if (_time_increment >= _value) {
                    ret = true;
                }
            }
            break;
        case DECREASE:
            if (_last_recorded_time.has_value() && (snapshot.cost.value() < _last_recorded_time.value())) {
                _time_increment = static_cast<int>(
                        _time_increment + (_last_recorded_time.value() - snapshot.cost.value()));
                if (_time_increment >= _value) {
                    ret = true;
                }
            }
            break;
    }

    _last_recorded_time = snapshot.fight_left_time_ms;
    return ret;
}

void BattleTimeCondition::reset_state()
{
    _time_increment = 0;
    is_first_frame = true;
}

void BattleTimeCondition::display(const ConditionLogCallback& log) const noexcept
{
    if (!log) {
        return;
    }
    _display_basic_info(log);
    log("Op      : " + std::string(wire_name(_op)));
    switch (_op) {
        case IN_RANGE:
            log("Range   : " + _time_str);
            break;
        case OVER:
        case BELOW:
        case INCREASE:
        case DECREASE:
            log("Value   : " + _time_str);
            break;
    }
}

void BattleTimeCondition::set_d_update_flag(UpdaterScheduleFlags& flags) const
{
    flags.updater_mask |= (1ULL << 7);
}

BAAS_NAMESPACE_END
