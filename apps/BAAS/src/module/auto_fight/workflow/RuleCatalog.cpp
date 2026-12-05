#include "module/auto_fight/workflow/RuleCatalog.h"

#include <algorithm>

BAAS_NAMESPACE_BEGIN

const std::vector<WorkflowRuleDescriptor>& list_workflow_rules()
{
    static const std::vector<WorkflowRuleDescriptor> rules = {
        {
            .rule_id = "workflow.json",
            .default_severity = DiagnosticSeverity::ERROR_DIAGNOSTIC,
            .diagnostic_codes = {"JSON_PARSE_ERROR", "OBJECT_KIND"},
            .source_component = "WorkflowParser.cpp",
            .summary = "Workflow input must be valid UTF-8 JSON with an object root.",
            .blocks_execution = true,
        },
        {
            .rule_id = "workflow.file",
            .default_severity = DiagnosticSeverity::ERROR_DIAGNOSTIC,
            .diagnostic_codes = {"FILE_READ_ERROR"},
            .source_component = "WorkflowFileParser.cpp",
            .summary = "Native workflow file must exist and be readable without I/O failure.",
            .blocks_execution = true,
        },
        {
            .rule_id = "workflow.options",
            .default_severity = DiagnosticSeverity::ERROR_DIAGNOSTIC,
            .diagnostic_codes = {"SERVER_NOT_SUPPORTED", "LANGUAGE_NOT_SUPPORTED"},
            .source_component = "WorkflowBasicInfoParser.cpp",
            .summary = "Emulator server and language must exist in embedded static.json server_language_choice.",
            .blocks_execution = true,
        },
        {
            .rule_id = "workflow.basic_info",
            .default_severity = DiagnosticSeverity::ERROR_DIAGNOSTIC,
            .diagnostic_codes = {
                "MISSING_REQUIRED_FIELD", "FIELD_TYPE", "FIELD_ENUM", "FIELD_RANGE", "RESOURCE_NOT_FOUND"
            },
            .source_component = "WorkflowBasicInfoParser.cpp",
            .summary = "Validates battle_type, formation, yolo_setting, BossHealth, BattleTime, and resource membership.",
            .blocks_execution = true,
        },
        {
            .rule_id = "workflow.action",
            .default_severity = DiagnosticSeverity::ERROR_DIAGNOSTIC,
            .diagnostic_codes = {
                "OBJECT_KIND", "ARRAY_KIND", "MISSING_REQUIRED_FIELD", "FIELD_TYPE",
                "FIELD_ENUM", "FIELD_RANGE", "REFERENCE_NOT_FOUND"
            },
            .source_component = "ActionParser.cpp",
            .summary = "Validates named action step arrays and step-specific parameters against formation skills and front objects.",
            .blocks_execution = true,
        },
        {
            .rule_id = "workflow.condition",
            .default_severity = DiagnosticSeverity::ERROR_DIAGNOSTIC,
            .diagnostic_codes = {
                "OBJECT_KIND", "MISSING_REQUIRED_FIELD", "FIELD_TYPE",
                "FIELD_ENUM", "FIELD_RANGE", "TIME_FORMAT", "REFERENCE_NOT_FOUND"
            },
            .source_component = "ConditionParser.cpp",
            .summary = "Validates primitive and combined condition fields, ranges, skill names, and time strings.",
            .blocks_execution = true,
        },
        {
            .rule_id = "workflow.state",
            .default_severity = DiagnosticSeverity::ERROR_DIAGNOSTIC,
            .diagnostic_codes = {"OBJECT_KIND", "ARRAY_KIND", "MISSING_REQUIRED_FIELD", "FIELD_TYPE"},
            .source_component = "StateParser.cpp",
            .summary = "Validates state objects, action bindings, ordered condition transitions, default_transition, and action_fail_transition.",
            .blocks_execution = true,
        },
        {
            .rule_id = "workflow.graph",
            .default_severity = DiagnosticSeverity::ERROR_DIAGNOSTIC,
            .diagnostic_codes = {
                "MISSING_REQUIRED_FIELD", "REFERENCE_NOT_FOUND", "CONDITION_DEPENDENCY_CYCLE",
                "STATE_UNREACHABLE", "ACTION_UNREFERENCED", "CONDITION_UNREFERENCED"
            },
            .source_component = "WorkflowGraph.cpp",
            .summary = "Validates cross-element references, DAG acyclicity of combined conditions, and reachability warnings.",
            .blocks_execution = true,
        },
        {
            .rule_id = "authoring.operation",
            .default_severity = DiagnosticSeverity::ERROR_DIAGNOSTIC,
            .diagnostic_codes = {
                "INVALID_OPERATION", "DUPLICATE_ELEMENT", "ELEMENT_NOT_FOUND",
                "ELEMENT_REFERENCED", "INDEX_OUT_OF_RANGE", "UNOWNED_FIELD", "REVISION_CONFLICT"
            },
            .source_component = "BatchExecutor.cpp",
            .summary = "Enforces atomic typed domain operations, reference-safe renames, and explicit non-cascading deletes.",
            .blocks_execution = true,
        },
        {
            .rule_id = "authoring.path_policy",
            .default_severity = DiagnosticSeverity::ERROR_DIAGNOSTIC,
            .diagnostic_codes = {
                "WORKSPACE_REQUIRED", "PARENT_TRAVERSAL_REJECTED", "ABSOLUTE_PATH_REJECTED",
                "SYMLINK_ESCAPE_REJECTED", "DISALLOWED_EXTENSION", "OVERWRITE_REQUIRED", "CONFIRM_DELETE_REQUIRED"
            },
            .source_component = "PathPolicy.cpp",
            .summary = "Confines native MCP file operations to the configured workspace root without symlink escape or implicit overwrite.",
            .blocks_execution = true,
        },
    };
    return rules;
}

const WorkflowRuleDescriptor* find_workflow_rule(const std::string& rule_id)
{
    const auto& rules = list_workflow_rules();
    const auto it = std::find_if(rules.begin(), rules.end(), [&](const WorkflowRuleDescriptor& item) {
        return item.rule_id == rule_id;
    });
    return it == rules.end() ? nullptr : &(*it);
}

nlohmann::ordered_json workflow_rule_to_json(const WorkflowRuleDescriptor& rule)
{
    return {
        {"rule_id", rule.rule_id},
        {"default_severity", rule.default_severity == DiagnosticSeverity::ERROR_DIAGNOSTIC ? "error" : "warning"},
        {"diagnostic_codes", rule.diagnostic_codes},
        {"source_component", rule.source_component},
        {"summary", rule.summary},
        {"blocks_execution", rule.blocks_execution},
    };
}

BAAS_NAMESPACE_END
