#ifndef BAAS_CPP_MODULE_AUTO_FIGHT_AUTHORING_AUTHORINGSERVICE_H_
#define BAAS_CPP_MODULE_AUTO_FIGHT_AUTHORING_AUTHORINGSERVICE_H_

#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "core_defines.h"
#include "module/auto_fight/authoring/BatchExecutor.h"
#include "module/auto_fight/workflow/WorkflowModel.h"

BAAS_NAMESPACE_BEGIN

constexpr int AUTHORING_CONTRACT_PROTOCOL_VERSION = 1;

nlohmann::ordered_json serialize_workflow_diagnostic(const WorkflowErrors& err);

nlohmann::ordered_json serialize_extracted_summary(
        const WorkflowModel& model,
        const std::string& raw_json
);

nlohmann::ordered_json serialize_workflow_outline(
        const WorkflowModel& model,
        const nlohmann::ordered_json& doc
);

nlohmann::ordered_json serialize_batch_result(const BatchExecutionResult& res);

// Pure JSON-in / JSON-out dispatcher shared identically by WASM baas_afw_invoke and Native callers.
std::string dispatch_authoring_json_request(
        const std::string& request_utf8,
        const std::string& baas_cpp_commit
) noexcept;

BAAS_NAMESPACE_END

#endif // BAAS_CPP_MODULE_AUTO_FIGHT_AUTHORING_AUTHORINGSERVICE_H_
