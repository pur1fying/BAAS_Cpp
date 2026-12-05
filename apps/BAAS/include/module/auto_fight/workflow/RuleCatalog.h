#ifndef BAAS_CPP_MODULE_AUTO_FIGHT_WORKFLOW_RULECATALOG_H_
#define BAAS_CPP_MODULE_AUTO_FIGHT_WORKFLOW_RULECATALOG_H_

#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "core_defines.h"
#include "module/auto_fight/workflow/WorkflowModel.h"

BAAS_NAMESPACE_BEGIN

struct WorkflowRuleDescriptor {
    std::string rule_id;
    DiagnosticSeverity default_severity = DiagnosticSeverity::ERROR_DIAGNOSTIC;
    std::vector<std::string> diagnostic_codes;
    std::string source_component;
    std::string summary;
    bool blocks_execution = true;
};

const std::vector<WorkflowRuleDescriptor>& list_workflow_rules();

const WorkflowRuleDescriptor* find_workflow_rule(const std::string& rule_id);

nlohmann::ordered_json workflow_rule_to_json(const WorkflowRuleDescriptor& rule);

BAAS_NAMESPACE_END

#endif // BAAS_CPP_MODULE_AUTO_FIGHT_WORKFLOW_RULECATALOG_H_
