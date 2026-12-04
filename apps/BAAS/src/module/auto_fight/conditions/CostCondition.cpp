#include "module/auto_fight/conditions/CostCondition.h"

#include <optional>
#include <string>

BAAS_NAMESPACE_BEGIN

CostCondition::CostCondition(
        const ConditionConfig& config,
        const ConditionIndex& indices
)
    : BaseCondition(config, indices),
      _op(config.numeric_op),
      _value(config.value),
      _range_min(config.range_min),
      _range_max(config.range_max)
{
    type = COST;
}

std::optional<bool> CostCondition::try_match(const BattleSnapshot& snapshot)
{
    if (!snapshot.cost.has_value()) {
        return std::nullopt;
    }
    if (is_first_frame) {
        _last_recorded_cost = snapshot.cost;
        is_first_frame = false;
        return std::nullopt;
    }

    std::optional<bool> ret;
    switch (_op) {
        case OVER:
            if (snapshot.cost >= _value) {
                ret = true;
            }
            break;
        case BELOW:
            if (snapshot.cost <= _value) {
                ret = true;
            }
            break;
        case IN_RANGE:
            if (snapshot.cost >= _range_min && snapshot.cost <= _range_max) {
                ret = true;
            }
            break;
        case INCREASE:
            if (_last_recorded_cost.has_value() && (*snapshot.cost > *_last_recorded_cost)) {
                _cost_increment = _cost_increment + (*snapshot.cost - *_last_recorded_cost);
                if (_cost_increment >= _value) {
                    ret = true;
                }
            }
            break;
        case DECREASE:
            if (_last_recorded_cost.has_value() && (*snapshot.cost < *_last_recorded_cost)) {
                _cost_increment = _cost_increment + (*_last_recorded_cost - *snapshot.cost);
                if (_cost_increment >= _value) {
                    ret = true;
                }
            }
            break;
    }

    _last_recorded_cost = snapshot.cost;
    return ret;
}

void CostCondition::reset_state()
{
    _cost_increment = 0.0;
    is_first_frame = true;
}

void CostCondition::display(const ConditionLogCallback& log) const noexcept
{
    if (!log) {
        return;
    }
    _display_basic_info(log);
    log("Op      : " + std::string(wire_name(_op)));
    switch (_op) {
        case IN_RANGE:
            log("Range   : [ " + std::to_string(_range_min) + ", " + std::to_string(_range_max) + " ]");
            break;
        case OVER:
        case BELOW:
        case INCREASE:
        case DECREASE:
            log("Value   : " + std::to_string(_value));
            break;
    }
}

void CostCondition::set_d_update_flag(UpdaterScheduleFlags& flags) const
{
    flags.updater_mask |= (1ULL << 0);
}

BAAS_NAMESPACE_END
