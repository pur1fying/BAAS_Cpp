#include "module/auto_fight/authoring/BatchExecutor.h"

#include <utility>

#include "module/auto_fight/workflow/AuthoringHash.h"
#include "module/auto_fight/workflow/WorkflowParser.h"

BAAS_NAMESPACE_BEGIN

BatchExecutionResult execute_operation_batch(
        EditableWorkflow& target,
        const OperationBatch& batch,
        bool preview_only,
        std::optional<std::uint64_t> expected_revision,
        const std::string& expected_sha256
)
{
    BatchExecutionResult result;
    result.previous_revision = target.revision();
    result.revision = target.revision();
    result.raw_json = target.raw_json();
    result.sha256 = target.sha256();

    if (expected_revision.has_value() && *expected_revision != target.revision()) {
        WorkflowErrors err;
        err.severity = DiagnosticSeverity::ERROR_DIAGNOSTIC;
        err.code = "REVISION_CONFLICT";
        err.rule_id = "authoring.operation";
        err.path = "/expected_revision";
        err.message = "Draft revision mismatch.";
        err.actual = target.revision();
        err.expected = *expected_revision;
        result.errors.push_back(std::move(err));
        return result;
    }

    if (!expected_sha256.empty() && expected_sha256 != target.sha256()) {
        WorkflowErrors err;
        err.severity = DiagnosticSeverity::ERROR_DIAGNOSTIC;
        err.code = "REVISION_CONFLICT";
        err.rule_id = "authoring.operation";
        err.path = "/expected_sha256";
        err.message = "Workflow SHA-256 digest mismatch.";
        err.actual = target.sha256();
        err.expected = expected_sha256;
        result.errors.push_back(std::move(err));
        return result;
    }

    nlohmann::ordered_json candidate_doc = target.document();
    for (const auto& op : batch) {
        WorkflowErrors op_err;
        if (!EditableWorkflow::apply_operation_to_document(candidate_doc, op, op_err)) {
            result.errors.push_back(std::move(op_err));
            return result;
        }
    }

    std::string candidate_raw = batch.empty() ? target.raw_json() : (candidate_doc.dump(2) + "\n");
    WorkflowParseOptions opts = target.parse_options();
    opts.error_mode = WorkflowParseErrorMode::ALL;
    WorkflowModel candidate_model = parse_workflow(candidate_raw, opts);

    for (const auto& diag : candidate_model.Errors) {
        if (diag.severity == DiagnosticSeverity::ERROR_DIAGNOSTIC) {
            result.errors.push_back(diag);
        } else {
            result.warnings.push_back(diag);
        }
    }

    if (!result.errors.empty()) {
        result.has_errors = true;
        result.applied = false;
        result.commit_eligible = false;
        return result;
    }

    result.has_errors = false;
    result.commit_eligible = true;
    result.domain_diff = compute_domain_diff(target.document(), candidate_doc);

    if (preview_only) {
        result.applied = false;
        result.raw_json = std::move(candidate_raw);
        result.sha256 = sha256_hex(result.raw_json);
        return result;
    }

    target.commit_candidate(std::move(candidate_doc), std::move(candidate_raw), std::move(candidate_model));
    result.applied = true;
    result.revision = target.revision();
    result.raw_json = target.raw_json();
    result.sha256 = target.sha256();
    return result;
}

BAAS_NAMESPACE_END
