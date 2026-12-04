#ifndef BAAS_CPP_MODULE_AUTO_FIGHT_BATTLESNAPSHOT_H_
#define BAAS_CPP_MODULE_AUTO_FIGHT_BATTLESNAPSHOT_H_

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <vector>

#include "core_defines.h"

BAAS_NAMESPACE_BEGIN

struct slot_skill {
    std::optional<int> index;
    std::optional<int> cost;
    std::optional<bool> is_active;

    void reset() noexcept
    {
        index.reset();
        cost.reset();
        is_active.reset();
    }
};

struct DetectedObjectBox {
    int x = 0;
    int y = 0;
    int width = 0;
    int height = 0;
};

struct DetectedObjectPosition {
    int class_id = -1;
    float confidence = 0.0f;
    DetectedObjectBox box;
};

struct UpdaterScheduleFlags {
    static constexpr std::uint64_t DEFAULT_UPDATER_MASK = (1ULL << 6);

    std::uint64_t updater_mask = 0;
    std::uint8_t boss_health_flags = 0;
    std::uint32_t skill_cost_mask = 0;
    std::vector<std::vector<int>> each_slot_possible_templates;
    std::map<int, bool> stop_when_skill_is_activate;

    void reset_for_round(std::size_t slot_count, std::uint64_t initial_mask = DEFAULT_UPDATER_MASK)
    {
        updater_mask = initial_mask;
        boss_health_flags = 0;
        skill_cost_mask = 0;
        each_slot_possible_templates.assign(slot_count, {});
        stop_when_skill_is_activate.clear();
    }
};

// Mutable battle observation state owned and mutated exclusively on the state-machine thread.
struct BattleSnapshot {
    int slot_count = 0;
    std::vector<slot_skill> skills;
    std::vector<slot_skill> skill_last_detect;
    std::vector<int> last_rel_skill_slot_idx;

    std::optional<double> cost;
    std::optional<long long> boss_current_health;
    std::optional<long long> boss_max_health;
    std::optional<int> fight_left_time_ms;
    std::optional<int> room_left_time_second;
    std::optional<std::uint8_t> acceleration_state;
    std::optional<bool> auto_state;

    std::map<int, std::optional<DetectedObjectPosition>> obj_last_appeared_pos;
    std::vector<DetectedObjectPosition> last_raw_yolo_detections;

    void init_slots(int count)
    {
        slot_count = count;
        skills.assign(static_cast<std::size_t>(count), slot_skill{});
        skill_last_detect.assign(static_cast<std::size_t>(count), slot_skill{});
    }

    void reset_round_skills() noexcept
    {
        for (auto& skill : skills) {
            skill.reset();
        }
    }

    void reset_all() noexcept
    {
        cost.reset();
        auto_state.reset();
        room_left_time_second.reset();
        boss_max_health.reset();
        fight_left_time_ms.reset();
        acceleration_state.reset();
        boss_current_health.reset();
        for (auto& skill : skills) {
            skill.reset();
        }
        for (auto& skill : skill_last_detect) {
            skill.reset();
        }
        for (auto& [_, pos] : obj_last_appeared_pos) {
            pos.reset();
        }
        last_raw_yolo_detections.clear();
    }
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_MODULE_AUTO_FIGHT_BATTLESNAPSHOT_H_
