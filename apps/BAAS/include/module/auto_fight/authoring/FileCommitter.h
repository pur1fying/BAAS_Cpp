#ifndef BAAS_CPP_MODULE_AUTO_FIGHT_AUTHORING_FILECOMMITTER_H_
#define BAAS_CPP_MODULE_AUTO_FIGHT_AUTHORING_FILECOMMITTER_H_

#include <string>
#include <vector>

#include "core_defines.h"
#include "module/auto_fight/authoring/DraftStore.h"
#include "module/auto_fight/authoring/PathPolicy.h"
#include "module/auto_fight/workflow/WorkflowModel.h"

BAAS_NAMESPACE_BEGIN

struct FileCommitOutcome {
    bool committed = false;
    std::string relative_path;
    std::string sha256;
    std::vector<WorkflowErrors> errors;
};

class FileCommitter {
public:
    FileCommitter(DraftStore& draft_store, const PathPolicy& path_policy);

    [[nodiscard]] FileCommitOutcome commit_draft(
            const std::string& draft_id,
            const std::string& target_relative_path,
            bool allow_overwrite,
            const std::string& expected_source_sha256 = ""
    );

private:
    DraftStore& draft_store_;
    const PathPolicy& path_policy_;
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_MODULE_AUTO_FIGHT_AUTHORING_FILECOMMITTER_H_
