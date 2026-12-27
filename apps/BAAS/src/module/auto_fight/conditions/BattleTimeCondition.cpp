#include "module/auto_fight/conditions/BattleTimeCondition.h"

#include <cstddef>
#include <optional>
#include <string>

BAAS_NAMESPACE_BEGIN

namespace {

std::string format_battle_time_ms(int milliseconds)
{
    if (milliseconds < 0) {
        milliseconds = 0;
    }
    const int minutes = milliseconds / (60 * 1000);
    const int rem = milliseconds % (60 * 1000);
    const int seconds = rem / 1000;
    const int rem_ms = rem % 1000;

    char buf[16];
    char* p = buf;
    if (minutes < 100) {
        *p++ = static_cast<char>('0' + (minutes / 10));
        *p++ = static_cast<char>('0' + (minutes % 10));
    } else {
        char rev[10];
        int n = 0;
        int m = minutes;
        while (m > 0) {
            rev[n++] = static_cast<char>('0' + (m % 10));
            m /= 10;
        }
        while (n > 0) {
            *p++ = rev[--n];
        }
    }
    *p++ = ':';
    *p++ = static_cast<char>('0' + (seconds / 10));
    *p++ = static_cast<char>('0' + (seconds % 10));
    *p++ = '.';
    *p++ = static_cast<char>('0' + (rem_ms / 100));
    *p++ = static_cast<char>('0' + ((rem_ms / 10) % 10));
    *p++ = static_cast<char>('0' + (rem_ms % 10));
    return std::string(buf, static_cast<std::size_t>(p - buf));
}

} // namespace

BattleTimeCondition::BattleTimeCondition(
        const ConditionConfig& config,
        const ConditionIndex& indices
)
    : BaseCondition(config, indices),
      _op(config.numeric_op),
      _value(config.time_value),
      _range_min(config.time_range_min),
      _range_max(config.time_range_max),
      _time_increment(0),
      is_first_frame(true)
{
    type = BATTLE_TIME;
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
    const int current = snapshot.fight_left_time_ms.value();
    if (is_first_frame) {
        _last_recorded_time = current;
        is_first_frame = false;
        return std::nullopt;
    }

    std::optional<bool> ret;
    switch (_op) {
        case OVER:
            if (current >= _value) {
                ret = true;
            }
            break;
        case BELOW:
            if (current <= _value) {
                ret = true;
            }
            break;
        case IN_RANGE:
            if (current >= _range_min && current <= _range_max) {
                ret = true;
            }
            break;
        case INCREASE:
            if (_last_recorded_time.has_value() && (current > *_last_recorded_time)) {
                _time_increment = _time_increment + (current - *_last_recorded_time);
                if (_time_increment >= _value) {
                    ret = true;
                }
            }
            break;
        case DECREASE:
            if (_last_recorded_time.has_value() && (current < *_last_recorded_time)) {
                _time_increment = _time_increment + (*_last_recorded_time - current);
                if (_time_increment >= _value) {
                    ret = true;
                }
            }
            break;
    }

    _last_recorded_time = current;
    return ret;
}

void BattleTimeCondition::reset_state()
{
    _last_recorded_time.reset();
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
