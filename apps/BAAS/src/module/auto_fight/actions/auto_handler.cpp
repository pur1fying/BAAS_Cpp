#include "module/auto_fight/actions/auto_handler.h"

#include <optional>

#include "BAASExceptions.h"
#include "module/auto_fight/workflow/ActionConfig.h"

BAAS_NAMESPACE_BEGIN

auto_handler::auto_handler(
        BattleActionContext& ctx,
        const ActionStepConfig& config
)
    : base_handler(ctx, config.desc),
      _op(config.auto_op)
{
}

bool auto_handler::execute()
{
    switch (_op) {
        case AutoOp::ON:
            ctx.solve_procedure("fight_set_auto_on", true);
            break;
        case AutoOp::OFF:
            ctx.solve_procedure("fight_set_auto_off", true);
            break;
        case AutoOp::OPPOSITE: {
            const std::optional<bool> auto_state = _get_fight_auto_state();
            if (!auto_state.has_value()) {
                if (logger) {
                    logger->BAASError("auto_handler failed to detect auto state.");
                }
                return false;
            }
            if (auto_state.value()) {
                ctx.solve_procedure("fight_set_auto_off", true);
            } else {
                ctx.solve_procedure("fight_set_auto_on", true);
            }
            break;
        }
    }

    return true;
}

void auto_handler::display() noexcept
{
}

std::optional<bool> auto_handler::_get_fight_auto_state()
{
    ProcedureResult out;
    try {
        ctx.solve_procedure("fight_get_auto_state", out, true);
        return out.matched_end_feature == "fight_auto_on";
    } catch (const HumanTakeOverError&) {
        throw;
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

BAAS_NAMESPACE_END
