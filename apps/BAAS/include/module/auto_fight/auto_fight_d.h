#ifndef BAAS_CPP_MODULE_AUTO_FIGHT_AUTO_FIGHT_D_H_
#define BAAS_CPP_MODULE_AUTO_FIGHT_AUTO_FIGHT_D_H_

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include <opencv2/core.hpp>

#include "ScreenshotFrame.h"
#include "core_defines.h"
#include "feature/FeatureCache.h"
#include "feature/FeatureContext.h"
#include "module/auto_fight/BattleSnapshot.h"
#include "module/auto_fight/RuntimeState.h"
#include "yolo/yolo_d.h"

BAAS_NAMESPACE_BEGIN

struct template_info {
    cv::Mat template_image;
    cv::Vec3b mean_rgb;
    std::vector<double> estimated_match_template_time_cost;
};

struct skill_template {
    std::string name;
    std::vector<template_info> skill_active_templates;
    std::vector<template_info> skill_inactive_templates;
};

// Static workflow catalog built once during AutoFight::init_workflow().
struct BattleCatalog {
    std::string battle_type;
    int slot_count = 0;
    std::string server;
    std::string language;
    std::string image_resource_prefix;

    std::vector<skill_template> all_possible_skills;
    std::map<std::string, int> skill_name_to_index_map;

    std::vector<std::string> all_possible_obj_names;
    std::vector<int> all_possible_obj_idx;
    std::map<std::string, int> obj_name_to_index_map;

    void clear()
    {
        battle_type.clear();
        slot_count = 0;
        server.clear();
        language.clear();
        image_resource_prefix.clear();
        all_possible_skills.clear();
        skill_name_to_index_map.clear();
        all_possible_obj_names.clear();
        all_possible_obj_idx.clear();
        obj_name_to_index_map.clear();
    }
};

// Immutable per-round snapshot shared via std::shared_ptr<const UpdaterRoundRequest> across workers.
struct UpdaterRoundRequest : UpdaterScheduleFlags {
    std::uint64_t round_id = 0;
    ScreenshotFrame frame;
    FeatureContext feature_context;
    std::vector<slot_skill> prior_skills;

    [[nodiscard]] FeatureContext make_feature_context() const
    {
        FeatureContext ctx = feature_context;
        ctx.frame = frame;
        return ctx;
    }
};

struct CostUpdateResult {
    double cost = 0.0;
};

struct BossHealthUpdateResult {
    bool update_current = false;
    bool update_max = false;
    std::optional<long long> current_health;
    std::optional<long long> max_health;
};

struct SkillNameDetectedEntry {
    int slot_idx = 0;
    int skill_idx = 0;
    bool is_active = false;
    bool activated_existing = false;
};

struct SkillNameUpdateResult {
    std::vector<SkillNameDetectedEntry> entries;
};

struct SkillCostUpdateResult {
    std::vector<std::pair<int, std::optional<int>>> slot_costs;
};

struct AccPhaseUpdateResult {
    std::optional<std::uint8_t> phase;
};

struct AutoStateUpdateResult {
    std::optional<bool> auto_on;
};

struct ObjectPositionUpdateResult {
    std::map<int, DetectedObjectPosition> positions;
    std::vector<DetectedObjectPosition> raw_detections;
};

struct BattleTimeUpdateResult {
    std::optional<int> fight_left_time_ms;
};

using UpdaterResult = std::variant<
        std::monostate,
        CostUpdateResult,
        BossHealthUpdateResult,
        SkillNameUpdateResult,
        SkillCostUpdateResult,
        AccPhaseUpdateResult,
        AutoStateUpdateResult,
        ObjectPositionUpdateResult,
        BattleTimeUpdateResult>;

struct CompletedUpdate {
    std::uint8_t updater_idx = 0;
    std::uint64_t round_id = 0;
    UpdaterResult result;
};

inline void apply_updater_result(BattleSnapshot& snapshot, const UpdaterResult& result)
{
    std::visit([&snapshot](const auto& value) {
        using T = std::decay_t<decltype(value)>;
        if constexpr (std::is_same_v<T, std::monostate>) {
            return;
        } else if constexpr (std::is_same_v<T, CostUpdateResult>) {
            snapshot.cost = value.cost;
        } else if constexpr (std::is_same_v<T, BossHealthUpdateResult>) {
            if (value.update_current) {
                snapshot.boss_current_health = value.current_health;
            }
            if (value.update_max) {
                snapshot.boss_max_health = value.max_health;
            }
        } else if constexpr (std::is_same_v<T, SkillNameUpdateResult>) {
            for (const auto& entry : value.entries) {
                if (entry.activated_existing) {
                    snapshot.skills[entry.slot_idx].is_active = true;
                    continue;
                }
                snapshot.skills[entry.slot_idx].index = entry.skill_idx;
                snapshot.skills[entry.slot_idx].is_active = entry.is_active;
                for (int j = 0; j < snapshot.slot_count; ++j) {
                    if (snapshot.skill_last_detect[j].index.has_value() &&
                        snapshot.skill_last_detect[j].index.value() == entry.skill_idx) {
                        snapshot.skill_last_detect[j].reset();
                        break;
                    }
                }
                snapshot.skill_last_detect[entry.slot_idx].index = entry.skill_idx;
                snapshot.skill_last_detect[entry.slot_idx].is_active = entry.is_active;
            }
        } else if constexpr (std::is_same_v<T, SkillCostUpdateResult>) {
            for (const auto& [slot_idx, cost] : value.slot_costs) {
                if (cost.has_value()) {
                    snapshot.skills[slot_idx].cost = cost.value();
                    snapshot.skill_last_detect[slot_idx].cost = cost.value();
                } else {
                    snapshot.skills[slot_idx].cost = std::nullopt;
                }
            }
        } else if constexpr (std::is_same_v<T, AccPhaseUpdateResult>) {
            snapshot.acceleration_state = value.phase;
        } else if constexpr (std::is_same_v<T, AutoStateUpdateResult>) {
            snapshot.auto_state = value.auto_on;
        } else if constexpr (std::is_same_v<T, ObjectPositionUpdateResult>) {
            snapshot.last_raw_yolo_detections = value.raw_detections;
            for (const auto& [cls_idx, pos] : value.positions) {
                snapshot.obj_last_appeared_pos[cls_idx] = pos;
            }
        } else if constexpr (std::is_same_v<T, BattleTimeUpdateResult>) {
            snapshot.fight_left_time_ms = value.fight_left_time_ms;
        }
    }, result);
}

BAAS_NAMESPACE_END

#endif // BAAS_CPP_MODULE_AUTO_FIGHT_AUTO_FIGHT_D_H_
