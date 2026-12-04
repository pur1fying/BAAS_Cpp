#include "module/auto_fight/actions/skill_handler.h"

#include <cstddef>
#include <memory>
#include <string>

#include "BAASExceptions.h"
#include "module/auto_fight/workflow/ActionConfig.h"
#include "module/auto_fight/workflow/ConditionConfig.h"
#include "utils/BAASChronoUtil.h"

BAAS_NAMESPACE_BEGIN

skill_handler::skill_handler(
        BattleActionContext& ctx,
        const ActionStepConfig& config
)
    : base_handler(ctx, config.desc),
      _skill_n_idx(0),
      _l_r_idx(config.last_release_index),
      _r_op(config.release_op),
      _t_op(config.target_op),
      _fixed_x(config.fixed_x),
      _fixed_y(config.fixed_y),
      _c_op(config.check_op),
      _c_v(config.check_value),
      _c_timeout(config.check_timeout)
{
    if (_r_op == NAME) {
        _skill_n_idx = static_cast<std::uint64_t>(ctx.skill_name_indices().at(config.skill_id));
    }
    for (const auto& name : config.target_objects) {
        _obj_idx.push_back(ctx.object_name_indices().at(name));
    }
    if (_c_op == C_DECREASE) {
        ConditionConfig condition;
        condition.type = ConditionType::COST;
        condition.timeout = _c_timeout;
        condition.numeric_op = NumericConditionOp::DECREASE;
        condition.value = _c_v;
        _cost_cond = std::make_unique<CostCondition>(condition);
    }
}

bool skill_handler::execute()
{
    _execute_prepare();
    switch (_r_op) {
        case AUTO:
            ctx.solve_procedure("fight_set_auto_on", true);
            break;
        case NAME: {
            int x = 0;
            int y = 0;
            int slot_idx = 0;
            _get_skill_n_slot_idx(slot_idx);
            _calc_target_p(x, y);
            _rel_skill(slot_idx, x, y);
            break;
        }
        case LAST_REL_IDX: {
            int x = 0;
            int y = 0;
            int slot_idx = 0;
            _get_l_r_slot_idx(slot_idx);
            _calc_target_p(x, y);
            _rel_skill(slot_idx, x, y);
            break;
        }
    }

    const bool release_check_passed = _execute_release_check();
    _execute_postprocess();
    // Preserve historical behavior: a failed post-release check is logged only.
    (void)release_check_passed;
    return true;
}

void skill_handler::display() noexcept
{
}

bool skill_handler::_C_decrease_check_loop()
{
    const long long start_t = BAASChronoUtil::getCurrentTimeMS();

    while (true) {
        ctx.ensure_running();
        const long long time_elapsed = BAASChronoUtil::getCurrentTimeMS() - start_t;
        if (time_elapsed >= _cost_cond->get_timeout()) {
            if (logger) {
                logger->sub_title("Skill Action C_decrease Check Timeout.");
            }
            return false;
        }
        ctx.update_cost_synchronously();
        if (_cost_cond->try_match(ctx.snapshot()).value_or(false)) {
            if (logger) {
                logger->sub_title("Skill Action C_decrease Check Passed.");
                if (ctx.snapshot().cost.has_value()) {
                    logger->BAASInfo("C After Skill Rel : [ " + std::to_string(*ctx.snapshot().cost) + " ]");
                }
            }
            return true;
        }
    }
}

void skill_handler::_execute_prepare()
{
    switch (_c_op) {
        case C_DECREASE:
            _cost_cond->reset_state();
            (void)_cost_cond->try_match(ctx.snapshot());
            if (logger && ctx.snapshot().cost.has_value()) {
                logger->BAASInfo("C Before Skill Rel : [ " + std::to_string(*ctx.snapshot().cost) + " ]");
            }
            break;
        case NO_CHECK:
            break;
    }
}

bool skill_handler::_execute_release_check()
{
    switch (_c_op) {
        case C_DECREASE:
            return _C_decrease_check_loop();
        case NO_CHECK:
            return true;
    }
    return true;
}

void skill_handler::_execute_postprocess()
{
    switch (_r_op) {
        case AUTO:
            ctx.solve_procedure("fight_set_auto_off", true);
            break;
        case NAME:
        case LAST_REL_IDX:
            break;
    }
}

void skill_handler::_get_skill_n_slot_idx(int& slot_idx)
{
    const auto& snapshot = ctx.snapshot();
    for (int i = 0; i < snapshot.slot_count; ++i) {
        if (snapshot.skill_last_detect[i].index.has_value() &&
            static_cast<std::uint64_t>(snapshot.skill_last_detect[i].index.value()) == _skill_n_idx) {
            slot_idx = i;
            return;
        }
    }
    if (logger) {
        logger->BAASError("Skill [ " + std::to_string(_skill_n_idx) + " ] not found in skills slot.");
    }
    throw RuntimeError("Skill [ " + std::to_string(_skill_n_idx) + " ] not found in skills slot.");
}

void skill_handler::_calc_target_p(int& x, int& y)
{
    const auto& positions = ctx.snapshot().obj_last_appeared_pos;
    switch (_t_op) {
        case FIXED:
            x = _fixed_x;
            y = _fixed_y;
            break;
        case YOLO_T_P_MEAN:
            x = 0;
            y = 0;
            for (const int obj_idx : _obj_idx) {
                const auto it = positions.find(obj_idx);
                if (it != positions.end() && it->second.has_value()) {
                    x += it->second->box.x + it->second->box.width / 2;
                    y += it->second->box.y;
                }
            }
            x /= static_cast<int>(_obj_idx.size());
            y /= static_cast<int>(_obj_idx.size());
            break;
        case YOLO_C_P_MEAN:
            x = 0;
            y = 0;
            for (const int obj_idx : _obj_idx) {
                const auto it = positions.find(obj_idx);
                if (it != positions.end() && it->second.has_value()) {
                    x += it->second->box.x + it->second->box.width / 2;
                    y += it->second->box.y + it->second->box.height / 2;
                }
            }
            x /= static_cast<int>(_obj_idx.size());
            y /= static_cast<int>(_obj_idx.size());
            break;
        case YOLO_G_P_MEAN:
            x = 0;
            y = 0;
            for (const int obj_idx : _obj_idx) {
                const auto it = positions.find(obj_idx);
                if (it != positions.end() && it->second.has_value()) {
                    x += it->second->box.x + it->second->box.width / 2;
                    y += it->second->box.y + it->second->box.height;
                }
            }
            x /= static_cast<int>(_obj_idx.size());
            y /= static_cast<int>(_obj_idx.size());
            break;
        case YOLO_L_P_MEAN:
            x = 0;
            y = 0;
            for (const int obj_idx : _obj_idx) {
                const auto it = positions.find(obj_idx);
                if (it != positions.end() && it->second.has_value()) {
                    x += it->second->box.x;
                    y += it->second->box.y + it->second->box.height / 2;
                }
            }
            x /= static_cast<int>(_obj_idx.size());
            y /= static_cast<int>(_obj_idx.size());
            break;
        case YOLO_R_P_MEAN:
            x = 0;
            y = 0;
            for (const int obj_idx : _obj_idx) {
                const auto it = positions.find(obj_idx);
                if (it != positions.end() && it->second.has_value()) {
                    x += it->second->box.x + it->second->box.width;
                    y += it->second->box.y + it->second->box.height / 2;
                }
            }
            x /= static_cast<int>(_obj_idx.size());
            y /= static_cast<int>(_obj_idx.size());
            break;
    }
}

void skill_handler::_rel_skill(int slot_idx, int x, int y)
{
    auto& history = ctx.snapshot().last_rel_skill_slot_idx;
    history.insert(history.begin(), slot_idx);
    history.resize(3);

    ProcedurePatch select_patch;
    select_patch.tentative_click = TentativeClickPatch{true, 891, 621, 1.0};
    ctx.solve_procedure("fight_select_slot_" + std::to_string(slot_idx), select_patch, true);

    ProcedurePatch release_patch;
    release_patch.override_first_possible_point = BAASPoint{x, y};
    release_patch.tentative_click = TentativeClickPatch{true, x, y, 0.5};
    ctx.solve_procedure("fight_release_skill_slot_" + std::to_string(slot_idx), release_patch, true);
}

void skill_handler::_get_l_r_slot_idx(int& slot_idx)
{
    const auto& history = ctx.snapshot().last_rel_skill_slot_idx;
    if (_l_r_idx < 0 || history.size() <= static_cast<std::size_t>(_l_r_idx)) {
        if (logger) {
            logger->BAASError("[ l_rel_idx ] out of range.");
        }
        throw ValueError("[ l_rel_idx ] out of range.");
    }
    slot_idx = history[static_cast<std::size_t>(_l_r_idx)];
    if (logger) {
        logger->BAASInfo("l_rel_idx : " + std::to_string(_l_r_idx) +
                " slot idx : " + std::to_string(slot_idx));
    }
}

BAAS_NAMESPACE_END
