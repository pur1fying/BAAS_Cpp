#include "module/auto_fight/actions/skip_ani_handler.h"

#include "BAASExceptions.h"
#include "module/auto_fight/workflow/ActionConfig.h"

BAAS_NAMESPACE_BEGIN

void skip_ani_handler::display() noexcept
{
}

skip_ani_handler::skip_ani_handler(
        BattleActionContext& ctx,
        const ActionStepConfig& config
)
    : base_handler(ctx, config.desc),
      _timeout(config.skip_animation_timeout)
{
    _patch.max_execute_time_sec = _timeout;
    _patch.tentative_click = TentativeClickPatch{true, 469, 194, 0.3};
}

bool skip_ani_handler::execute()
{
    try {
        ctx.solve_procedure("fight_try_skip_animation", _patch, true);
    } catch (const HumanTakeOverError&) {
        throw;
    } catch (const std::exception&) {
        return false;
    }

    ctx.solve_procedure("fight_confirm_skip_animation", true);
    return true;
}

BAAS_NAMESPACE_END
