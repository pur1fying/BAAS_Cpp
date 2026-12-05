#ifndef BAAS_CPP_MODULE_AUTO_FIGHT_ACTIONS_AUTO_HANDLER_H_
#define BAAS_CPP_MODULE_AUTO_FIGHT_ACTIONS_AUTO_HANDLER_H_

#include <optional>

#include "module/auto_fight/actions/base_handler.h"
#include "module/auto_fight/workflow/ActionConfig.h"

BAAS_NAMESPACE_BEGIN

class auto_handler : public base_handler {
public:
    auto_handler(
            BattleActionContext& ctx,
            const ActionStepConfig& config
    );

    bool execute() override;

    void display() noexcept override;

private:
    std::optional<bool> _get_fight_auto_state();

    AutoOp _op;
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_MODULE_AUTO_FIGHT_ACTIONS_AUTO_HANDLER_H_
