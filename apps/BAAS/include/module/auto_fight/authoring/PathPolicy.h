#ifndef BAAS_CPP_MODULE_AUTO_FIGHT_AUTHORING_PATHPOLICY_H_
#define BAAS_CPP_MODULE_AUTO_FIGHT_AUTHORING_PATHPOLICY_H_

#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include "core_defines.h"
#include "module/auto_fight/workflow/WorkflowModel.h"

BAAS_NAMESPACE_BEGIN

struct ResolvedWorkspacePath {
    std::filesystem::path canonical_root;
    std::filesystem::path target_path;
    std::string normalized_relative;
    bool exists = false;
};

class PathPolicy {
public:
    static std::optional<PathPolicy> from_workspace_root(
            const std::filesystem::path& workspace_root,
            std::string& out_error
    );

    [[nodiscard]] const std::filesystem::path& canonical_root() const noexcept
    {
        return canonical_root_;
    }

    [[nodiscard]] bool resolve_json_path(
            const std::string& relative_path,
            ResolvedWorkspacePath& out_resolved,
            WorkflowErrors& out_error
    ) const;

    [[nodiscard]] std::vector<std::string> list_workspace_json_files() const;

private:
    explicit PathPolicy(std::filesystem::path canonical_root);

    std::filesystem::path canonical_root_;
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_MODULE_AUTO_FIGHT_AUTHORING_PATHPOLICY_H_
