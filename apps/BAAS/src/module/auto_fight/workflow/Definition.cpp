#include "module/auto_fight/workflow/Definition.h"

#include <algorithm>

#include "module/auto_fight/workflow/WorkflowNames.h"

BAAS_NAMESPACE_BEGIN

namespace {

template<class Array>
std::vector<std::string> to_vec(const Array& arr)
{
    return std::vector<std::string>(arr.begin(), arr.end());
}

} // namespace

const std::vector<ActionStepDefinition>& action_step_definitions()
{
    static const std::vector<ActionStepDefinition> defs = {
        {
            .type = ActionType::ACC,
            .wire_type = "acc",
            .fields = {
                {"t", FieldValueKind::STRING, true, ReferenceSlotKind::NONE, {"acc"}, "Action step type"},
                {"op", FieldValueKind::STRING, true, ReferenceSlotKind::NONE, to_vec(ACC_OP_NAMES), "Acceleration phase (1, 2, 3)"},
                {"desc", FieldValueKind::STRING, false, ReferenceSlotKind::NONE, {}, "Step description"},
            },
        },
        {
            .type = ActionType::AUTO,
            .wire_type = "auto",
            .fields = {
                {"t", FieldValueKind::STRING, true, ReferenceSlotKind::NONE, {"auto"}, "Action step type"},
                {"op", FieldValueKind::STRING, true, ReferenceSlotKind::NONE, to_vec(AUTO_OP_NAMES), "Auto battle toggle"},
                {"desc", FieldValueKind::STRING, false, ReferenceSlotKind::NONE, {}, "Step description"},
            },
        },
        {
            .type = ActionType::SKIP_ANIMATION,
            .wire_type = "skip_animation",
            .fields = {
                {"t", FieldValueKind::STRING, true, ReferenceSlotKind::NONE, {"skip_animation"}, "Action step type"},
                {"timeout", FieldValueKind::NUMBER, false, ReferenceSlotKind::NONE, {}, "Skip animation timeout in seconds"},
                {"desc", FieldValueKind::STRING, false, ReferenceSlotKind::NONE, {}, "Step description"},
            },
        },
        {
            .type = ActionType::RESTART,
            .wire_type = "restart",
            .fields = {
                {"t", FieldValueKind::STRING, true, ReferenceSlotKind::NONE, {"restart"}, "Action step type"},
                {"desc", FieldValueKind::STRING, false, ReferenceSlotKind::NONE, {}, "Step description"},
            },
        },
        {
            .type = ActionType::SKILL,
            .wire_type = "skill",
            .fields = {
                {"t", FieldValueKind::STRING, true, ReferenceSlotKind::NONE, {"skill"}, "Action step type"},
                {"op", FieldValueKind::STRING, true, ReferenceSlotKind::NONE, to_vec(RELEASE_OP_NAMES), "Skill release mode (auto, name, l_rel_p)"},
                {"skill_n", FieldValueKind::STRING, false, ReferenceSlotKind::SKILL, {}, "Skill student name when op is name"},
                {"l_rel_idx", FieldValueKind::INTEGER, false, ReferenceSlotKind::NONE, {}, "Zero-based skill slot index (0..2) when op is l_rel_p"},
                {"target", FieldValueKind::OBJECT, false, ReferenceSlotKind::NONE, {}, "Skill release target specification (fixed or yolo_*_p)"},
                {"check", FieldValueKind::OBJECT, false, ReferenceSlotKind::NONE, {}, "Post-release verification (none, C_decrease)"},
                {"desc", FieldValueKind::STRING, false, ReferenceSlotKind::NONE, {}, "Step description"},
            },
        },
    };
    return defs;
}

const ActionStepDefinition* find_action_step_definition(const std::string& wire_type)
{
    const auto& defs = action_step_definitions();
    const auto it = std::find_if(defs.begin(), defs.end(), [&](const ActionStepDefinition& def) {
        return def.wire_type == wire_type;
    });
    return it == defs.end() ? nullptr : &(*it);
}

const std::vector<ConditionDefinition>& condition_definitions()
{
    static const std::vector<ConditionDefinition> defs = {
        {
            .type = ConditionType::COST,
            .wire_type = "cost",
            .fields = {
                {"type", FieldValueKind::STRING, true, ReferenceSlotKind::NONE, {"cost"}, "Condition type"},
                {"op", FieldValueKind::STRING, true, ReferenceSlotKind::NONE, to_vec(NUMERIC_OP_NAMES), "Cost comparison operator"},
                {"value", FieldValueKind::NUMBER, false, ReferenceSlotKind::NONE, {}, "Cost threshold or delta"},
                {"range", FieldValueKind::NUMBER_PAIR, false, ReferenceSlotKind::NONE, {}, "Inclusive [min, max] cost range when op is in_range"},
                {"timeout", FieldValueKind::INTEGER, false, ReferenceSlotKind::NONE, {}, "Condition evaluation timeout in ms"},
                {"desc", FieldValueKind::STRING, false, ReferenceSlotKind::NONE, {}, "Condition description"},
                {"and", FieldValueKind::STRING_ARRAY, false, ReferenceSlotKind::CONDITION, {}, "Conjunctive child conditions"},
                {"or", FieldValueKind::STRING_ARRAY, false, ReferenceSlotKind::CONDITION, {}, "Disjunctive child conditions"},
            },
        },
        {
            .type = ConditionType::BOSS_HEALTH,
            .wire_type = "boss_health",
            .fields = {
                {"type", FieldValueKind::STRING, true, ReferenceSlotKind::NONE, {"boss_health"}, "Condition type"},
                {"op", FieldValueKind::STRING, true, ReferenceSlotKind::NONE, to_vec(HEALTH_OP_NAMES), "Boss health comparison operator"},
                {"value", FieldValueKind::NUMBER, false, ReferenceSlotKind::NONE, {}, "Boss health value"},
                {"range", FieldValueKind::NUMBER_PAIR, false, ReferenceSlotKind::NONE, {}, "Inclusive [min, max] health range"},
                {"timeout", FieldValueKind::INTEGER, false, ReferenceSlotKind::NONE, {}, "Condition evaluation timeout in ms"},
                {"desc", FieldValueKind::STRING, false, ReferenceSlotKind::NONE, {}, "Condition description"},
                {"and", FieldValueKind::STRING_ARRAY, false, ReferenceSlotKind::CONDITION, {}, "Conjunctive child conditions"},
                {"or", FieldValueKind::STRING_ARRAY, false, ReferenceSlotKind::CONDITION, {}, "Disjunctive child conditions"},
            },
        },
        {
            .type = ConditionType::SKILL_NAME,
            .wire_type = "skill_name",
            .fields = {
                {"type", FieldValueKind::STRING, true, ReferenceSlotKind::NONE, {"skill_name"}, "Condition type"},
                {"op", FieldValueKind::STRING, true, ReferenceSlotKind::NONE, to_vec(SKILL_NAME_OP_NAMES), "Skill slot detection operator"},
                {"name", FieldValueKind::STRING, true, ReferenceSlotKind::SKILL, {}, "Student skill name"},
                {"p", FieldValueKind::INTEGER, false, ReferenceSlotKind::NONE, {}, "Zero-based slot index when op is at or at_ready"},
                {"timeout", FieldValueKind::INTEGER, false, ReferenceSlotKind::NONE, {}, "Condition evaluation timeout in ms"},
                {"desc", FieldValueKind::STRING, false, ReferenceSlotKind::NONE, {}, "Condition description"},
                {"and", FieldValueKind::STRING_ARRAY, false, ReferenceSlotKind::CONDITION, {}, "Conjunctive child conditions"},
                {"or", FieldValueKind::STRING_ARRAY, false, ReferenceSlotKind::CONDITION, {}, "Disjunctive child conditions"},
            },
        },
        {
            .type = ConditionType::BATTLE_TIME,
            .wire_type = "battle_time",
            .fields = {
                {"type", FieldValueKind::STRING, true, ReferenceSlotKind::NONE, {"battle_time"}, "Condition type"},
                {"op", FieldValueKind::STRING, true, ReferenceSlotKind::NONE, to_vec(NUMERIC_OP_NAMES), "Battle remaining time operator"},
                {"value", FieldValueKind::NUMBER, false, ReferenceSlotKind::NONE, {}, "Numeric time threshold"},
                {"range", FieldValueKind::NUMBER_PAIR, false, ReferenceSlotKind::NONE, {}, "Inclusive [min, max] battle time range"},
                {"timeout", FieldValueKind::INTEGER, false, ReferenceSlotKind::NONE, {}, "Condition evaluation timeout in ms"},
                {"desc", FieldValueKind::STRING, false, ReferenceSlotKind::NONE, {}, "Condition description"},
                {"and", FieldValueKind::STRING_ARRAY, false, ReferenceSlotKind::CONDITION, {}, "Conjunctive child conditions"},
                {"or", FieldValueKind::STRING_ARRAY, false, ReferenceSlotKind::CONDITION, {}, "Disjunctive child conditions"},
            },
        },
        {
            .type = ConditionType::AND_COMBINED,
            .wire_type = "and_combined",
            .fields = {
                {"type", FieldValueKind::STRING, true, ReferenceSlotKind::NONE, {"and_combined"}, "Condition type"},
                {"timeout", FieldValueKind::INTEGER, false, ReferenceSlotKind::NONE, {}, "Condition evaluation timeout in ms"},
                {"desc", FieldValueKind::STRING, false, ReferenceSlotKind::NONE, {}, "Condition description"},
                {"and", FieldValueKind::STRING_ARRAY, false, ReferenceSlotKind::CONDITION, {}, "Conjunctive child conditions"},
                {"or", FieldValueKind::STRING_ARRAY, false, ReferenceSlotKind::CONDITION, {}, "Disjunctive child conditions"},
            },
        },
        {
            .type = ConditionType::OR_COMBINED,
            .wire_type = "or_combined",
            .fields = {
                {"type", FieldValueKind::STRING, true, ReferenceSlotKind::NONE, {"or_combined"}, "Condition type"},
                {"timeout", FieldValueKind::INTEGER, false, ReferenceSlotKind::NONE, {}, "Condition evaluation timeout in ms"},
                {"desc", FieldValueKind::STRING, false, ReferenceSlotKind::NONE, {}, "Condition description"},
                {"and", FieldValueKind::STRING_ARRAY, false, ReferenceSlotKind::CONDITION, {}, "Conjunctive child conditions"},
                {"or", FieldValueKind::STRING_ARRAY, false, ReferenceSlotKind::CONDITION, {}, "Disjunctive child conditions"},
            },
        },
    };
    return defs;
}

const ConditionDefinition* find_condition_definition(const std::string& wire_type)
{
    const auto& defs = condition_definitions();
    const auto it = std::find_if(defs.begin(), defs.end(), [&](const ConditionDefinition& def) {
        return def.wire_type == wire_type;
    });
    return it == defs.end() ? nullptr : &(*it);
}

bool is_owned_action_step_field(const std::string& wire_type, const std::string& field_name)
{
    const auto* def = find_action_step_definition(wire_type);
    if (def == nullptr) {
        return false;
    }
    return std::any_of(def->fields.begin(), def->fields.end(), [&](const FieldDefinition& field) {
        return field.name == field_name && field.name != "t";
    });
}

bool is_owned_condition_field(const std::string& wire_type, const std::string& field_name)
{
    const auto* def = find_condition_definition(wire_type);
    if (def == nullptr) {
        return false;
    }
    return std::any_of(def->fields.begin(), def->fields.end(), [&](const FieldDefinition& field) {
        return field.name == field_name && field.name != "type";
    });
}

BAAS_NAMESPACE_END
