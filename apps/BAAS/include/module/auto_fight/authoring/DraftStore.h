#ifndef BAAS_CPP_MODULE_AUTO_FIGHT_AUTHORING_DRAFTSTORE_H_
#define BAAS_CPP_MODULE_AUTO_FIGHT_AUTHORING_DRAFTSTORE_H_

#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "core_defines.h"
#include "module/auto_fight/authoring/BatchExecutor.h"
#include "module/auto_fight/authoring/EditableWorkflow.h"
#include "module/auto_fight/authoring/PathPolicy.h"
#include "module/auto_fight/authoring/RecoveryStore.h"

BAAS_NAMESPACE_BEGIN

struct DraftSnapshot {
    std::string draft_id;
    std::string relative_path;
    std::string server;
    std::string language;
    std::string status = "open"; // "open" | "committed" | "aborted"
    std::string source_sha256;
    std::uint64_t revision = 0;
    std::string raw_json;
    std::string draft_sha256;
    bool commit_eligible = false;
    std::vector<WorkflowErrors> diagnostics;
};

class DraftStore {
public:
    DraftStore(const PathPolicy& path_policy, RecoveryStore& recovery_store);

    [[nodiscard]] bool open_from_file(
            const std::string& relative_path,
            const std::string& server,
            const std::string& language,
            DraftSnapshot& out_snapshot,
            WorkflowErrors& out_error
    );

    [[nodiscard]] bool create_minimal_draft(
            const std::string& relative_path,
            const std::string& start_state_name,
            const std::string& server,
            const std::string& language,
            DraftSnapshot& out_snapshot,
            WorkflowErrors& out_error
    );

    [[nodiscard]] BatchExecutionResult apply_operations(
            const std::string& draft_id,
            const OperationBatch& batch,
            bool preview_only = false,
            std::optional<std::uint64_t> expected_revision = std::nullopt
    );

    [[nodiscard]] std::optional<DraftSnapshot> get_draft(const std::string& draft_id) const;

    [[nodiscard]] std::size_t open_draft_count() const;

    [[nodiscard]] std::vector<DraftSnapshot> list_drafts() const;

    [[nodiscard]] bool abort_draft(const std::string& draft_id, WorkflowErrors& out_error);

    [[nodiscard]] bool mark_committed(
            const std::string& draft_id,
            const std::string& committed_relative_path,
            const std::string& new_source_sha256
    );

private:
    struct ManagedDraft {
        mutable std::mutex mutex;
        std::string draft_id;
        std::string relative_path;
        std::string server;
        std::string language;
        std::string status = "open";
        std::string source_sha256;
        EditableWorkflow workflow;

        ManagedDraft(
                std::string id,
                std::string rel,
                std::string srv,
                std::string lang,
                std::string src_sha,
                EditableWorkflow wf
        )
            : draft_id(std::move(id)),
              relative_path(std::move(rel)),
              server(std::move(srv)),
              language(std::move(lang)),
              source_sha256(std::move(src_sha)),
              workflow(std::move(wf))
        {
        }
    };

    [[nodiscard]] std::vector<std::shared_ptr<ManagedDraft>> entries() const;

    static DraftSnapshot to_snapshot(const ManagedDraft& entry);

    const PathPolicy& path_policy_;
    RecoveryStore& recovery_store_;
    mutable std::mutex mutex_;
    std::uint64_t next_id_ = 1;
    std::map<std::string, std::shared_ptr<ManagedDraft>> drafts_;
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_MODULE_AUTO_FIGHT_AUTHORING_DRAFTSTORE_H_
