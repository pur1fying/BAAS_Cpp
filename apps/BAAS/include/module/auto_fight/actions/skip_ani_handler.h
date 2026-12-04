#ifndef BAAS_CPP_MODULE_AUTO_FIGHT_ACTIONS_SKIP_ANI_HANDLER_H_
#define BAAS_CPP_MODULE_AUTO_FIGHT_ACTIONS_SKIP_ANI_HANDLER_H_

#include "base_handler.h"
#include "module/auto_fight/workflow/ActionConfig.h"
#include "procedure/ProcedureContext.h"

BAAS_NAMESPACE_BEGIN

class skip_ani_handler : public base_handler {
public:
    skip_ani_handler(
            BAAS* baas,
            auto_fight_d* data,
            const ActionStepConfig& config
    );

    bool execute() noexcept override;

    void display() noexcept override;

private:
    ProcedurePatch _patch;
    double _timeout = 3.0;
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_MODULE_AUTO_FIGHT_ACTIONS_SKIP_ANI_HANDLER_H_
