#include "module/auto_fight/actions/restart_handler.h"

#include "log/BAASModuleLogger.h"
#include "module/auto_fight/workflow/ActionConfig.h"

BAAS_NAMESPACE_BEGIN

namespace {

const auto kLog = baas_get_logger("autofight.action.restart");

} // namespace

restart_handler::restart_handler(
        BattleActionContext& ctx,
        const ActionStepConfig& config
)
    : base_handler(ctx, config.desc)
{
}

bool restart_handler::execute()
{
    BAAS_LOG_INFO(kLog, "fight_restart");
    ctx.solve_procedure("UI-GO-TO_fight_pause_page", true);

    ctx.snapshot().last_rel_skill_slot_idx.clear();
    ctx.solve_procedure("fight_execute_restart", true);

    ctx.snapshot().reset_all();
    return true;
}

void restart_handler::display() noexcept
{
}

BAAS_NAMESPACE_END
