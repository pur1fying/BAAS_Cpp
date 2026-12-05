#include "module/auto_fight/authoring/FileCommitter.h"

#include <utility>

#include "module/auto_fight/authoring/AtomicFile.h"

BAAS_NAMESPACE_BEGIN

namespace {

WorkflowErrors make_commit_error(const std::string& code, const std::string& message)
{
    WorkflowErrors err;
    err.severity = DiagnosticSeverity::ERROR_DIAGNOSTIC;
    err.code = code;
    err.rule_id = "authoring.path_policy";
    err.path = "";
    err.message = message;
    return err;
}

} // namespace

FileCommitter::FileCommitter(DraftStore& draft_store, const PathPolicy& path_policy)
    : draft_store_(draft_store),
      path_policy_(path_policy)
{
}

FileCommitOutcome FileCommitter::commit_draft(
        const std::string& draft_id,
        const std::string& target_relative_path,
        bool allow_overwrite,
        const std::string& expected_source_sha256
)
{
    FileCommitOutcome out;
    const auto snap = draft_store_.get_draft(draft_id);
    if (!snap.has_value()) {
        out.errors.push_back(make_commit_error("DRAFT_NOT_FOUND", "Unknown draft_id: " + draft_id));
        return out;
    }
    if (snap->status != "open") {
        out.errors.push_back(make_commit_error("DRAFT_NOT_OPEN", "Draft is not open."));
        return out;
    }
    if (!snap->commit_eligible) {
        out.errors = snap->diagnostics;
        if (out.errors.empty()) {
            out.errors.push_back(make_commit_error("WORKFLOW_INVALID", "Draft contains validation errors."));
        }
        return out;
    }

    const std::string effective_rel = target_relative_path.empty() ? snap->relative_path : target_relative_path;
    ResolvedWorkspacePath resolved;
    WorkflowErrors path_err;
    if (!path_policy_.resolve_json_path(effective_rel, resolved, path_err)) {
        out.errors.push_back(std::move(path_err));
        return out;
    }

    const std::string effective_expected_sha = expected_source_sha256.empty()
            ? (effective_rel == snap->relative_path ? snap->source_sha256 : std::string{})
            : expected_source_sha256;

    const auto write_res = atomic_write_regular_file(
            resolved.target_path,
            snap->raw_json,
            allow_overwrite,
            effective_expected_sha
    );
    if (!write_res.ok) {
        out.errors.push_back(make_commit_error(write_res.error_code, write_res.message));
        return out;
    }

    (void)draft_store_.mark_committed(draft_id, resolved.normalized_relative, write_res.sha256);
    out.committed = true;
    out.relative_path = resolved.normalized_relative;
    out.sha256 = write_res.sha256;
    return out;
}

BAAS_NAMESPACE_END
