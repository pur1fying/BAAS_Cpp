#include "module/auto_fight/actions/acc_handler.h"

#include "module/auto_fight/workflow/ActionConfig.h"

BAAS_NAMESPACE_BEGIN

acc_handler::acc_handler(
        BattleActionContext& ctx,
        const ActionStepConfig& config
)
    : base_handler(ctx, config.desc),
      _op(config.acc_op)
{
}

bool acc_handler::execute()
{
    switch (_op) {
        case AccOp::PHASE_1:
            ctx.solve_procedure("fight_set_acc_phase_1", true);
            break;
        case AccOp::PHASE_2:
            ctx.solve_procedure("fight_set_acc_phase_2", true);
            break;
        case AccOp::PHASE_3:
            ctx.solve_procedure("fight_set_acc_phase_3", true);
            break;
    }

    return true;
}

void acc_handler::display() noexcept
{
}

BAAS_NAMESPACE_END
