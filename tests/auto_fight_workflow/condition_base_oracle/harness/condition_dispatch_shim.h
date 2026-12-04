#pragma once

#include "BAAS.h"
#include "module/auto_fight/auto_fight_d.h"

#include "module/auto_fight/conditions/AndCombinedCondition.h"
#include "module/auto_fight/conditions/BattleTimeCondition.h"
#include "module/auto_fight/conditions/BossHealthCondition.h"
#include "module/auto_fight/conditions/CostCondition.h"
#include "module/auto_fight/conditions/OrCombinedCondition.h"
#include "module/auto_fight/conditions/SkillNameCondition.h"
#include "module/auto_fight/constants.h"

#include <cassert>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

BAAS_NAMESPACE_BEGIN

class AutoFight {
public:
    explicit AutoFight(BAAS* value_baas)
        : baas(value_baas), logger(value_baas->get_logger()) {}

    void _condition_pre_check();
    void _init_all_cond();
    void _init_self_cond();
    void _init_single_cond(const BAASConfig& d_cond);
    std::optional<bool> _recursive_cond_j(std::uint64_t cond_idx);
    bool _recursive_check_cond_timeout(std::uint64_t cond_idx);
    void _recursive_set_d_update_flags(std::uint64_t cond_idx);

    [[nodiscard]] bool _cond_is_pending(std::uint64_t index) const {
        return !_cond_is_matched_recorder[index].has_value();
    }
    [[nodiscard]] bool _cond_is_satisfied(std::uint64_t index) const {
        assert(_cond_is_matched_recorder[index].has_value());
        return *_cond_is_matched_recorder[index];
    }
    [[nodiscard]] bool _cond_is_dissatisfied(std::uint64_t index) const {
        assert(_cond_is_matched_recorder[index].has_value());
        return !*_cond_is_matched_recorder[index];
    }

    BAAS* baas;
    BAASLogger* logger;
    auto_fight_d d_auto_f;
    std::vector<std::unique_ptr<BaseCondition>> all_cond;
    std::vector<std::optional<bool>> _cond_is_matched_recorder;
    std::vector<std::optional<bool>> _cond_self_matched;
    std::vector<bool> _cond_checked;
    std::map<std::string, std::uint64_t> _cond_name_idx_map;
    long long _state_cond_j_elapsed_t = 0;
};

BAAS_NAMESPACE_END
