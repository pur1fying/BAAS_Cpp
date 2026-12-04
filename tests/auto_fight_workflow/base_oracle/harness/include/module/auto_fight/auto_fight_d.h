#pragma once
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>
#include "BAAS.h"
#include "module/auto_fight/screenshot_data/BaseDataUpdater.h"
namespace baas {
struct oracle_skill { std::string name; };
struct oracle_slot { std::optional<std::uint64_t> index; };
struct oracle_box { int x = 0; int y = 0; int width = 0; int height = 0; };
struct oracle_object { oracle_box box; };
struct auto_fight_d {
    BAASConfig d_fight;
    std::vector<oracle_skill> all_possible_skills;
    std::vector<std::string> all_possible_obj_names;
    std::map<std::string, int, std::less<>> obj_name_to_index_map;
    std::vector<int> last_rel_skill_slot_idx;
    int slot_count = 0;
    std::vector<oracle_slot> skill_last_detect;
    std::vector<std::optional<oracle_object>> obj_last_appeared_pos;
    std::vector<std::shared_ptr<BaseDataUpdater>> d_updaters{std::make_shared<BaseDataUpdater>()};
    std::optional<double> cost = 0.0;
    void reset_all() {}
};
}
