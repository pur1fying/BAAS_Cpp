#ifndef BAAS_CPP_MODULE_AUTO_FIGHT_ACTIONS_RESTART_HANDLER_H_
#define BAAS_CPP_MODULE_AUTO_FIGHT_ACTIONS_RESTART_HANDLER_H_

#include "module/auto_fight/actions/base_handler.h"
#include "module/auto_fight/workflow/ActionConfig.h"

BAAS_NAMESPACE_BEGIN

class restart_handler : public base_handler {
public:
    restart_handler(
            BattleActionContext& ctx,
            const ActionStepConfig& config
    );

    bool execute() override;

    void display() noexcept override;
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_MODULE_AUTO_FIGHT_ACTIONS_RESTART_HANDLER_H_
