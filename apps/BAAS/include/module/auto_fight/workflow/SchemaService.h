#ifndef BAAS_CPP_MODULE_AUTO_FIGHT_WORKFLOW_SCHEMASERVICE_H_
#define BAAS_CPP_MODULE_AUTO_FIGHT_WORKFLOW_SCHEMASERVICE_H_

#include <string>

#include <nlohmann/json.hpp>

#include "core_defines.h"

BAAS_NAMESPACE_BEGIN

struct SchemaQueryOptions {
    std::string target = "workflow";
    std::string server = "CN";
    std::string language = "zh-cn";
    std::string workflow_json;
    nlohmann::ordered_json partial_input = nlohmann::ordered_json::object();
};

// Generates contextual JSON Schema (Draft 2020-12) grounded in WorkflowResources and
// optional live workflow context. Schema is an authoring aid only and never replaces
// parse_workflow semantic validation.
nlohmann::ordered_json build_contextual_schema(const SchemaQueryOptions& options);

BAAS_NAMESPACE_END

#endif // BAAS_CPP_MODULE_AUTO_FIGHT_WORKFLOW_SCHEMASERVICE_H_
