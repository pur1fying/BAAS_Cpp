#ifndef BAAS_CPP_MODULE_AUTO_FIGHT_ACTIONS_BASE_HANDLER_H_
#define BAAS_CPP_MODULE_AUTO_FIGHT_ACTIONS_BASE_HANDLER_H_

#include <map>
#include <string>

#include "BAASLogger.h"
#include "core_defines.h"
#include "module/auto_fight/BattleSnapshot.h"
#include "procedure/ProcedureContext.h"

BAAS_NAMESPACE_BEGIN

class BattleActionContext {
public:
    using NameIndexMap = std::map<std::string, int>;

    virtual ~BattleActionContext() = default;

    [[nodiscard]] virtual BAASLogger* logger() const noexcept = 0;

    [[nodiscard]] virtual const NameIndexMap& skill_name_indices() const noexcept = 0;

    [[nodiscard]] virtual const NameIndexMap& object_name_indices() const noexcept = 0;

    [[nodiscard]] virtual BattleSnapshot& snapshot() noexcept = 0;

    [[nodiscard]] virtual const BattleSnapshot& snapshot() const noexcept = 0;

    virtual void ensure_running() = 0;

    virtual void solve_procedure(const std::string& name, bool skip_first_screenshot = true) = 0;

    virtual void solve_procedure(
            const std::string& name,
            ProcedureResult& out,
            bool skip_first_screenshot = true
    ) = 0;

    virtual void solve_procedure(
            const std::string& name,
            const ProcedurePatch& patch,
            bool skip_first_screenshot = true
    ) = 0;

    virtual void update_cost_synchronously() = 0;
};

class base_handler {
public:
    base_handler(
            BattleActionContext& ctx,
            std::string desc
    );

    virtual ~base_handler() = default;

    virtual bool execute();

    virtual void display();

protected:
    BattleActionContext& ctx;
    BAASLogger* logger = nullptr;
    std::string desc;
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_MODULE_AUTO_FIGHT_ACTIONS_BASE_HANDLER_H_
