#include "module/auto_fight/authoring/DraftStore.h"

#include <utility>

#include "module/auto_fight/authoring/AtomicFile.h"

BAAS_NAMESPACE_BEGIN

namespace {

WorkflowErrors make_store_error(const std::string& code, const std::string& message)
{
    WorkflowErrors err;
    err.severity = DiagnosticSeverity::ERROR_DIAGNOSTIC;
    err.code = code;
    err.rule_id = "authoring.operation";
    err.path = "/draft_id";
    err.message = message;
    return err;
}

} // namespace

DraftStore::DraftStore(const PathPolicy& path_policy, RecoveryStore& recovery_store)
    : path_policy_(path_policy),
      recovery_store_(recovery_store)
{
}

DraftSnapshot DraftStore::to_snapshot(const ManagedDraft& entry)
{
    DraftSnapshot snap;
    snap.draft_id = entry.draft_id;
    snap.relative_path = entry.relative_path;
    snap.server = entry.server;
    snap.language = entry.language;
    snap.status = entry.status;
    snap.source_sha256 = entry.source_sha256;
    snap.revision = entry.workflow.revision();
    snap.raw_json = entry.workflow.raw_json();
    snap.draft_sha256 = entry.workflow.sha256();
    snap.commit_eligible = (entry.status == "open") && !entry.workflow.model().has_errors();
    snap.diagnostics = entry.workflow.model().Errors;
    return snap;
}

bool DraftStore::open_from_file(
        const std::string& relative_path,
        const std::string& server,
        const std::string& language,
        DraftSnapshot& out_snapshot,
        WorkflowErrors& out_error
)
{
    ResolvedWorkspacePath resolved;
    if (!path_policy_.resolve_json_path(relative_path, resolved, out_error)) {
        return false;
    }

    const auto read_res = atomic_read_regular_file(resolved.target_path);
    if (!read_res.ok) {
        out_error = make_store_error(read_res.error_code, read_res.message);
        return false;
    }

    const WorkflowParseOptions opts{
        .EmulatorServer = server,
        .EmulatorLanguage = language,
        .error_mode = WorkflowParseErrorMode::ALL,
    };
    std::vector<WorkflowErrors> parse_errors;
    auto editable = EditableWorkflow::from_json_bytes(read_res.bytes, opts, 0, parse_errors);
    if (!editable.has_value()) {
        out_error = parse_errors.empty()
                ? make_store_error("JSON_PARSE_ERROR", "Failed to parse workflow JSON.")
                : parse_errors.front();
        return false;
    }

    std::string draft_id;
    std::shared_ptr<ManagedDraft> created;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        draft_id = "draft-" + std::to_string(next_id_++);
        created = std::make_shared<ManagedDraft>(
                draft_id,
                resolved.normalized_relative,
                server,
                language,
                read_res.sha256,
                std::move(*editable)
        );
        drafts_.emplace(draft_id, created);
    }

    RecoveryRecord rec{
        .draft_id = draft_id,
        .relative_path = resolved.normalized_relative,
        .server = server,
        .language = language,
        .revision = 0,
        .source_sha256 = read_res.sha256,
        .raw_json = created->workflow.raw_json(),
        .lifecycle = "open",
    };
    std::string rec_err;
    (void)recovery_store_.save_record(rec, rec_err);

    out_snapshot = to_snapshot(*created);
    return true;
}

bool DraftStore::create_minimal_draft(
        const std::string& relative_path,
        const std::string& start_state_name,
        const std::string& server,
        const std::string& language,
        DraftSnapshot& out_snapshot,
        WorkflowErrors& out_error
)
{
    std::string norm_rel;
    if (!relative_path.empty()) {
        ResolvedWorkspacePath resolved;
        if (!path_policy_.resolve_json_path(relative_path, resolved, out_error)) {
            return false;
        }
        norm_rel = resolved.normalized_relative;
    }

    const WorkflowParseOptions opts{
        .EmulatorServer = server,
        .EmulatorLanguage = language,
        .error_mode = WorkflowParseErrorMode::ALL,
    };
    EditableWorkflow wf = EditableWorkflow::create_minimal(start_state_name, opts);
    if (wf.model().has_errors()) {
        out_error = wf.model().Errors.front();
        return false;
    }

    std::string draft_id;
    std::shared_ptr<ManagedDraft> created;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        draft_id = "draft-" + std::to_string(next_id_++);
        created = std::make_shared<ManagedDraft>(
                draft_id, norm_rel, server, language, "", std::move(wf));
        drafts_.emplace(draft_id, created);
    }

    RecoveryRecord rec{
        .draft_id = draft_id,
        .relative_path = norm_rel,
        .server = server,
        .language = language,
        .revision = 0,
        .source_sha256 = "",
        .raw_json = created->workflow.raw_json(),
        .lifecycle = "open",
    };
    std::string rec_err;
    (void)recovery_store_.save_record(rec, rec_err);

    out_snapshot = to_snapshot(*created);
    return true;
}

BatchExecutionResult DraftStore::apply_operations(
        const std::string& draft_id,
        const OperationBatch& batch,
        bool preview_only,
        std::optional<std::uint64_t> expected_revision
)
{
    std::shared_ptr<ManagedDraft> entry;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = drafts_.find(draft_id);
        if (it != drafts_.end()) {
            entry = it->second;
        }
    }
    if (!entry) {
        BatchExecutionResult missing;
        missing.errors.push_back(make_store_error("DRAFT_NOT_FOUND", "Unknown draft_id: " + draft_id));
        return missing;
    }

    std::lock_guard<std::mutex> entry_lock(entry->mutex);
    if (entry->status != "open") {
        BatchExecutionResult closed;
        closed.previous_revision = entry->workflow.revision();
        closed.revision = entry->workflow.revision();
        closed.raw_json = entry->workflow.raw_json();
        closed.sha256 = entry->workflow.sha256();
        closed.errors.push_back(make_store_error("DRAFT_NOT_OPEN", "Draft is no longer open (status=" + entry->status + ")."));
        return closed;
    }

    BatchExecutionResult res = execute_operation_batch(
            entry->workflow, batch, preview_only, expected_revision);
    if (res.applied) {
        RecoveryRecord rec{
            .draft_id = entry->draft_id,
            .relative_path = entry->relative_path,
            .server = entry->server,
            .language = entry->language,
            .revision = entry->workflow.revision(),
            .source_sha256 = entry->source_sha256,
            .raw_json = entry->workflow.raw_json(),
            .lifecycle = "open",
        };
        std::string rec_err;
        (void)recovery_store_.save_record(rec, rec_err);
    }
    return res;
}

std::optional<DraftSnapshot> DraftStore::get_draft(const std::string& draft_id) const
{
    std::shared_ptr<ManagedDraft> entry;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = drafts_.find(draft_id);
        if (it != drafts_.end()) {
            entry = it->second;
        }
    }
    if (!entry) {
        return std::nullopt;
    }
    std::lock_guard<std::mutex> entry_lock(entry->mutex);
    return to_snapshot(*entry);
}

std::vector<std::shared_ptr<DraftStore::ManagedDraft>> DraftStore::entries() const
{
    std::vector<std::shared_ptr<ManagedDraft>> result;
    std::lock_guard lock(mutex_);
    for (const auto& pair : drafts_) {
        result.push_back(pair.second);
    }
    return result;
}

std::size_t DraftStore::open_draft_count() const
{
    std::size_t count = 0;
    for (const auto& draft : entries()) {
        std::lock_guard lock(draft->mutex);
        if (draft->status == "open") {
            ++count;
        }
    }
    return count;
}

std::vector<DraftSnapshot> DraftStore::list_drafts() const
{
    const auto entries = this->entries();
    std::vector<DraftSnapshot> out;
    out.reserve(entries.size());
    for (const auto& ptr : entries) {
        std::lock_guard<std::mutex> entry_lock(ptr->mutex);
        out.push_back(to_snapshot(*ptr));
    }
    return out;
}

bool DraftStore::abort_draft(const std::string& draft_id, WorkflowErrors& out_error)
{
    std::shared_ptr<ManagedDraft> entry;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = drafts_.find(draft_id);
        if (it != drafts_.end()) {
            entry = it->second;
        }
    }
    if (!entry) {
        out_error = make_store_error("DRAFT_NOT_FOUND", "Unknown draft_id: " + draft_id);
        return false;
    }

    std::lock_guard<std::mutex> entry_lock(entry->mutex);
    entry->status = "aborted";
    RecoveryRecord rec{
        .draft_id = entry->draft_id,
        .relative_path = entry->relative_path,
        .server = entry->server,
        .language = entry->language,
        .revision = entry->workflow.revision(),
        .source_sha256 = entry->source_sha256,
        .raw_json = entry->workflow.raw_json(),
        .lifecycle = "aborted",
    };
    std::string rec_err;
    (void)recovery_store_.save_record(rec, rec_err);
    return true;
}

bool DraftStore::mark_committed(
        const std::string& draft_id,
        const std::string& committed_relative_path,
        const std::string& new_source_sha256
)
{
    std::shared_ptr<ManagedDraft> entry;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = drafts_.find(draft_id);
        if (it != drafts_.end()) {
            entry = it->second;
        }
    }
    if (!entry) {
        return false;
    }

    std::lock_guard<std::mutex> entry_lock(entry->mutex);
    entry->status = "committed";
    entry->relative_path = committed_relative_path;
    entry->source_sha256 = new_source_sha256;

    RecoveryRecord rec{
        .draft_id = entry->draft_id,
        .relative_path = entry->relative_path,
        .server = entry->server,
        .language = entry->language,
        .revision = entry->workflow.revision(),
        .source_sha256 = entry->source_sha256,
        .raw_json = entry->workflow.raw_json(),
        .lifecycle = "committed",
    };
    std::string rec_err;
    (void)recovery_store_.save_record(rec, rec_err);
    return true;
}

BAAS_NAMESPACE_END
