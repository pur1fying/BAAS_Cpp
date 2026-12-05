#ifndef BAAS_CPP_MODULE_AUTO_FIGHT_AUTHORING_BATCHEXECUTOR_H_
#define BAAS_CPP_MODULE_AUTO_FIGHT_AUTHORING_BATCHEXECUTOR_H_

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "core_defines.h"
#include "module/auto_fight/authoring/DomainDiff.h"
#include "module/auto_fight/authoring/EditableWorkflow.h"
#include "module/auto_fight/authoring/Operation.h"
#include "module/auto_fight/workflow/WorkflowModel.h"

BAAS_NAMESPACE_BEGIN

struct BatchExecutionResult {
    bool applied = false;
    bool commit_eligible = false;
    bool has_errors = true;
    std::uint64_t previous_revision = 0;
    std::uint64_t revision = 0;
    std::string raw_json;
    std::string sha256;
    std::vector<WorkflowErrors> errors;
    std::vector<WorkflowErrors> warnings;
    std::vector<DomainDiffEntry> domain_diff;
};

BatchExecutionResult execute_operation_batch(
        EditableWorkflow& target,
        const OperationBatch& batch,
        bool preview_only = false,
        std::optional<std::uint64_t> expected_revision = std::nullopt,
        const std::string& expected_sha256 = ""
);

BAAS_NAMESPACE_END

#endif // BAAS_CPP_MODULE_AUTO_FIGHT_AUTHORING_BATCHEXECUTOR_H_
