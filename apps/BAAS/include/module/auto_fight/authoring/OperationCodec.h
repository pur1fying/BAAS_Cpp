#ifndef BAAS_CPP_MODULE_AUTO_FIGHT_AUTHORING_OPERATIONCODEC_H_
#define BAAS_CPP_MODULE_AUTO_FIGHT_AUTHORING_OPERATIONCODEC_H_

#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "core_defines.h"
#include "module/auto_fight/authoring/Operation.h"
#include "module/auto_fight/workflow/WorkflowModel.h"

BAAS_NAMESPACE_BEGIN

const std::vector<std::string>& supported_operation_names();

std::string authoring_operation_name(const AuthoringOperation& op);

bool decode_authoring_operation(
        const nlohmann::ordered_json& item,
        const std::string& json_path,
        AuthoringOperation& out_op,
        WorkflowErrors& out_error
);

bool decode_operation_batch(
        const nlohmann::ordered_json& batch_json,
        OperationBatch& out_batch,
        std::vector<WorkflowErrors>& out_errors
);

nlohmann::ordered_json encode_authoring_operation(const AuthoringOperation& op);

BAAS_NAMESPACE_END

#endif // BAAS_CPP_MODULE_AUTO_FIGHT_AUTHORING_OPERATIONCODEC_H_
