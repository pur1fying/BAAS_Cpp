#pragma once

#include "BAAS.h"

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace baas {

struct oracle_skill { std::string name; };
struct oracle_slot {
    std::optional<std::uint64_t> index;
    std::optional<bool> is_active;
    void reset() { index.reset(); is_active.reset(); }
};

struct auto_fight_d {
    BAASConfig d_fight;
    std::vector<std::string> all_possible_obj_names;
    std::vector<oracle_skill> all_possible_skills;
    int slot_count = 3;
    std::vector<oracle_slot> skills;
    std::vector<std::vector<int>> each_slot_possible_templates;
    std::map<std::uint64_t, bool> stop_when_skill_is_activate;
    std::int64_t d_updater_mask = 0;
    std::optional<double> cost;
    std::optional<double> boss_current_health;
    std::optional<double> boss_max_health;
    std::optional<int> fight_left_time_ms;
    int boss_health_update_flag = 0;
};

}  // namespace baas
