#ifndef BAAS_CPP_MODULE_AUTO_FIGHT_AUTHORING_OPERATION_H_
#define BAAS_CPP_MODULE_AUTO_FIGHT_AUTHORING_OPERATION_H_

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <variant>
#include <vector>

#include <nlohmann/json.hpp>

#include "core_defines.h"

BAAS_NAMESPACE_BEGIN

struct SetStartStateOp {
    std::string state_name;
};

struct SetBattleTypeOp {
    std::string battle_type;
};

struct SetFormationOp {
    std::optional<std::vector<std::string>> front;
    std::optional<std::vector<std::string>> back;
    std::optional<std::int32_t> slot_count;
    std::optional<std::vector<std::string>> all_appeared_skills;
};

struct SetYoloSettingOp {
    std::optional<std::string> model;
    std::optional<std::string> nms_type;
    std::optional<std::int64_t> update_interval;
};

struct ClearYoloSettingOp {};

struct SetBossHealthOp {
    nlohmann::ordered_json config;
};

struct ClearBossHealthOp {};

struct SetBattleTimeOp {
    nlohmann::ordered_json config;
};

struct ClearBattleTimeOp {};

struct CreateActionOp {
    std::string name;
    std::vector<nlohmann::ordered_json> steps;
};

struct CloneActionOp {
    std::string source_name;
    std::string new_name;
};

struct RenameActionOp {
    std::string old_name;
    std::string new_name;
};

struct DeleteActionOp {
    std::string name;
};

struct InsertActionStepOp {
    std::string action_name;
    nlohmann::ordered_json step;
    std::optional<std::size_t> index;
};

struct ReplaceActionStepOp {
    std::string action_name;
    std::size_t index = 0;
    nlohmann::ordered_json step;
};

struct UpdateActionStepOp {
    std::string action_name;
    std::size_t index = 0;
    nlohmann::ordered_json fields;
};

struct MoveActionStepOp {
    std::string action_name;
    std::size_t from_index = 0;
    std::size_t to_index = 0;
};

struct DeleteActionStepOp {
    std::string action_name;
    std::size_t index = 0;
};

struct CreateConditionOp {
    std::string name;
    nlohmann::ordered_json config;
};

struct CloneConditionOp {
    std::string source_name;
    std::string new_name;
};

struct RenameConditionOp {
    std::string old_name;
    std::string new_name;
};

struct ReplaceConditionOp {
    std::string name;
    nlohmann::ordered_json config;
};

struct UpdateConditionOp {
    std::string name;
    nlohmann::ordered_json fields;
};

struct DeleteConditionOp {
    std::string name;
};

struct AddConditionDependencyOp {
    std::string condition_name;
    std::string relation; // "and" or "or"
    std::string referenced_condition;
    std::optional<std::size_t> index;
};

struct RemoveConditionDependencyOp {
    std::string condition_name;
    std::string relation; // "and" or "or"
    std::size_t index = 0;
};

struct MoveConditionDependencyOp {
    std::string condition_name;
    std::string relation; // "and" or "or"
    std::size_t from_index = 0;
    std::size_t to_index = 0;
};

struct CreateStateOp {
    std::string name;
    std::optional<std::string> desc;
};

struct CloneStateOp {
    std::string source_name;
    std::string new_name;
};

struct RenameStateOp {
    std::string old_name;
    std::string new_name;
};

struct DeleteStateOp {
    std::string name;
};

struct SetStateDescOp {
    std::string state_name;
    std::string desc;
};

struct ClearStateDescOp {
    std::string state_name;
};

struct SetStateActionOp {
    std::string state_name;
    std::string action_name;
};

struct ClearStateActionOp {
    std::string state_name;
};

struct SetDefaultTransitionOp {
    std::string state_name;
    std::string target_state;
};

struct ClearDefaultTransitionOp {
    std::string state_name;
};

struct SetActionFailTransitionOp {
    std::string state_name;
    std::string target_state;
};

struct ClearActionFailTransitionOp {
    std::string state_name;
};

struct InsertConditionTransitionOp {
    std::string state_name;
    std::string condition_name;
    std::string target_state;
    std::optional<std::size_t> index;
};

struct UpdateConditionTransitionOp {
    std::string state_name;
    std::size_t index = 0;
    std::optional<std::string> condition_name;
    std::optional<std::string> target_state;
};

struct MoveConditionTransitionOp {
    std::string state_name;
    std::size_t from_index = 0;
    std::size_t to_index = 0;
};

struct DeleteConditionTransitionOp {
    std::string state_name;
    std::size_t index = 0;
};

using AuthoringOperation = std::variant<
    SetStartStateOp,
    SetBattleTypeOp,
    SetFormationOp,
    SetYoloSettingOp,
    ClearYoloSettingOp,
    SetBossHealthOp,
    ClearBossHealthOp,
    SetBattleTimeOp,
    ClearBattleTimeOp,
    CreateActionOp,
    CloneActionOp,
    RenameActionOp,
    DeleteActionOp,
    InsertActionStepOp,
    ReplaceActionStepOp,
    UpdateActionStepOp,
    MoveActionStepOp,
    DeleteActionStepOp,
    CreateConditionOp,
    CloneConditionOp,
    RenameConditionOp,
    ReplaceConditionOp,
    UpdateConditionOp,
    DeleteConditionOp,
    AddConditionDependencyOp,
    RemoveConditionDependencyOp,
    MoveConditionDependencyOp,
    CreateStateOp,
    CloneStateOp,
    RenameStateOp,
    DeleteStateOp,
    SetStateDescOp,
    ClearStateDescOp,
    SetStateActionOp,
    ClearStateActionOp,
    SetDefaultTransitionOp,
    ClearDefaultTransitionOp,
    SetActionFailTransitionOp,
    ClearActionFailTransitionOp,
    InsertConditionTransitionOp,
    UpdateConditionTransitionOp,
    MoveConditionTransitionOp,
    DeleteConditionTransitionOp
>;

static_assert(std::variant_size_v<AuthoringOperation> == 43);

using OperationBatch = std::vector<AuthoringOperation>;

BAAS_NAMESPACE_END

#endif // BAAS_CPP_MODULE_AUTO_FIGHT_AUTHORING_OPERATION_H_
