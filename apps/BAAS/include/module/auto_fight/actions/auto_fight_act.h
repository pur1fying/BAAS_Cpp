#ifndef BAAS_CPP_MODULE_AUTO_FIGHT_ACTIONS_AUTO_FIGHT_ACT_H_
#define BAAS_CPP_MODULE_AUTO_FIGHT_ACTIONS_AUTO_FIGHT_ACT_H_

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "module/auto_fight/RuntimeState.h"
#include "module/auto_fight/actions/base_handler.h"
#include "module/auto_fight/workflow/ActionConfig.h"

BAAS_NAMESPACE_BEGIN

class auto_fight_act {
public:
    explicit auto_fight_act(BattleActionContext& ctx);

    bool _execute(std::uint64_t act_id);

    inline auto act_find(const std::string& act_name)
    {
        return act_name_idx_map.find(act_name);
    }

    inline auto act_end() const noexcept
    {
        return act_name_idx_map.end();
    }

    inline std::uint64_t size() const noexcept
    {
        return act_name_idx_map.size();
    }

    const WorkflowNameIndex& name_indices() const noexcept
    {
        return act_name_idx_map;
    }

    [[nodiscard]] const std::string& action_name(std::uint64_t act_id) const noexcept
    {
        return act_names[act_id];
    }

    void _init_all_act(const std::map<std::string, std::optional<ActionConfig>>& actions);

private:
    BattleActionContext& ctx;
    BAASLogger* logger = nullptr;
    std::map<std::string, std::uint64_t> act_name_idx_map;
    std::vector<std::string> act_names;
    std::vector<std::vector<std::unique_ptr<base_handler>>> all_act;
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_MODULE_AUTO_FIGHT_ACTIONS_AUTO_FIGHT_ACT_H_
