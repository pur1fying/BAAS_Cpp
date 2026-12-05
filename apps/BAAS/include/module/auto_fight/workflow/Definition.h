#ifndef BAAS_CPP_MODULE_AUTO_FIGHT_WORKFLOW_DEFINITION_H_
#define BAAS_CPP_MODULE_AUTO_FIGHT_WORKFLOW_DEFINITION_H_

#include <string>
#include <vector>

#include "core_defines.h"
#include "module/auto_fight/workflow/ActionConfig.h"
#include "module/auto_fight/workflow/ConditionConfig.h"

BAAS_NAMESPACE_BEGIN

enum class FieldValueKind {
    STRING,
    INTEGER,
    NUMBER,
    BOOLEAN,
    STRING_ARRAY,
    NUMBER_PAIR,
    OCR_REGION,
    OBJECT
};

enum class ReferenceSlotKind {
    NONE,
    STATE,
    ACTION,
    CONDITION,
    SKILL,
    YOLO_OBJECT,
    YOLO_MODEL,
    OCR_MODEL
};

struct FieldDefinition {
    std::string name;
    FieldValueKind kind = FieldValueKind::STRING;
    bool required = false;
    ReferenceSlotKind reference = ReferenceSlotKind::NONE;
    std::vector<std::string> allowed_values;
    std::string description;
};

struct ActionStepDefinition {
    ActionType type = ActionType::ACC;
    std::string wire_type;
    std::vector<FieldDefinition> fields;
};

struct ConditionDefinition {
    ConditionType type = ConditionType::COST;
    std::string wire_type;
    std::vector<FieldDefinition> fields;
};

const std::vector<ActionStepDefinition>& action_step_definitions();

const ActionStepDefinition* find_action_step_definition(const std::string& wire_type);

const std::vector<ConditionDefinition>& condition_definitions();

const ConditionDefinition* find_condition_definition(const std::string& wire_type);

bool is_owned_action_step_field(const std::string& wire_type, const std::string& field_name);

bool is_owned_condition_field(const std::string& wire_type, const std::string& field_name);

BAAS_NAMESPACE_END

#endif // BAAS_CPP_MODULE_AUTO_FIGHT_WORKFLOW_DEFINITION_H_
