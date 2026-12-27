#include "module/auto_fight/actions/auto_fight_act.h"

#include <cassert>
#include <cstdint>
#include <map>
#include <optional>
#include <string>

#include "BAASExceptions.h"
#include "module/auto_fight/actions/ActionFactory.h"

BAAS_NAMESPACE_BEGIN

auto_fight_act::auto_fight_act(BattleActionContext& ctx)
    : ctx(ctx)
{
}

bool auto_fight_act::_execute(std::uint64_t act_id)
{
    assert(act_id < all_act.size());
    if (act_id >= all_act.size()) {
        throw ValueError("Action index out of range.");
    }

    for (auto& handler : all_act[act_id]) {
        if (!handler->execute()) {
            return false;
        }
    }

    return true;
}

void auto_fight_act::_init_all_act(
        const std::map<std::string, std::optional<ActionConfig>>& actions
)
{
    act_name_idx_map.clear();
    act_names.clear();
    all_act.clear();
    act_names.reserve(actions.size());
    all_act.reserve(actions.size());
    for (const auto& [name, action] : actions) {
        if (!action.has_value()) {
            throw ValueError("Missing ActionConfig for action: " + name);
        }
        act_name_idx_map.emplace(name, all_act.size());
        act_names.push_back(name);
        auto& handlers = all_act.emplace_back();
        handlers.reserve(action->steps.size());
        for (const auto& step : action->steps) {
            if (!step) {
                throw ValueError("Null ActionStepConfig in action: " + name);
            }
            handlers.push_back(create_baas_action_handler(ctx, *step));
        }
    }
}

BAAS_NAMESPACE_END
