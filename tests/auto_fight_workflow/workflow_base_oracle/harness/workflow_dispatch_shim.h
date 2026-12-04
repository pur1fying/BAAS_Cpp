#pragma once

#include "BAAS.h"
#include "config/BAASConfig.h"

#include <cassert>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

BAAS_NAMESPACE_BEGIN

struct trans_info { std::uint64_t cond_idx; std::uint64_t next_sta_idx; };
struct state_info {
    std::optional<std::uint64_t> act_id;
    std::vector<trans_info> transitions;
    std::optional<std::uint64_t> default_trans;
    std::optional<std::uint64_t> act_fail_trans;
    std::string desc;
    std::string name;
};

struct auto_fight_d { BAASConfig d_fight; };

class auto_fight_act {
public:
    using Map = std::map<std::string, std::uint64_t>;
    [[nodiscard]] Map::const_iterator act_find(const std::string& name) const { return actions.find(name); }
    [[nodiscard]] Map::const_iterator act_end() const { return actions.end(); }
    Map actions;
};

class AutoFight {
public:
    explicit AutoFight(BAAS* value_baas)
        : baas(value_baas), logger(value_baas->get_logger()), _actions(new auto_fight_act) {}
    ~AutoFight() { delete _actions; }

    void _init_all_state();
    void _init_start_state();
    void _init_self_state();
    void _init_single_state(const BAASConfig& d_state);
    void _state_pre_check();
    void _state_cond_j();
    bool _try_default_trans();
    std::optional<bool> _recursive_cond_j(std::uint64_t cond_idx) {
        return recursive_results.at(cond_idx);
    }
    [[nodiscard]] bool _cond_is_pending(std::uint64_t index) const {
        return !_cond_is_matched_recorder.at(index).has_value();
    }
    [[nodiscard]] bool _cond_is_satisfied(std::uint64_t index) const {
        assert(_cond_is_matched_recorder.at(index).has_value());
        return *_cond_is_matched_recorder.at(index);
    }

    BAAS* baas;
    BAASLogger* logger;
    auto_fight_d d_auto_f;
    auto_fight_act* _actions;
    std::vector<state_info> all_states;
    std::map<std::string, std::uint64_t> _state_name_idx_map;
    std::map<std::string, std::uint64_t> _cond_name_idx_map;
    std::uint64_t _curr_state_idx = 0;
    std::optional<std::uint64_t> _state_trans_next_state_idx;
    bool _state_flg_all_trans_cond_dissatisfied = false;
    std::vector<std::optional<bool>> _cond_is_matched_recorder;
    std::vector<bool> _cond_checked;
    std::vector<std::optional<bool>> recursive_results;
    std::string start_state_name;
};

BAAS_NAMESPACE_END

