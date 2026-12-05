#ifndef BAAS_CPP_MODULE_AUTO_FIGHT_AUTHORING_EDITABLEWORKFLOW_H_
#define BAAS_CPP_MODULE_AUTO_FIGHT_AUTHORING_EDITABLEWORKFLOW_H_

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "core_defines.h"
#include "module/auto_fight/authoring/Operation.h"
#include "module/auto_fight/workflow/WorkflowModel.h"
#include "module/auto_fight/workflow/WorkflowParser.h"

BAAS_NAMESPACE_BEGIN

class EditableWorkflow {
public:
    static std::optional<EditableWorkflow> from_json_bytes(
            const std::string& raw_json,
            const WorkflowParseOptions& options,
            std::uint64_t initial_revision,
            std::vector<WorkflowErrors>& out_errors
    );

    static EditableWorkflow create_minimal(
            const std::string& start_state_name,
            const WorkflowParseOptions& options
    );

    [[nodiscard]] const nlohmann::ordered_json& document() const noexcept
    {
        return document_;
    }

    [[nodiscard]] const std::string& raw_json() const noexcept
    {
        return raw_json_;
    }

    [[nodiscard]] const std::string& sha256() const noexcept
    {
        return sha256_;
    }

    [[nodiscard]] std::uint64_t revision() const noexcept
    {
        return revision_;
    }

    [[nodiscard]] const WorkflowParseOptions& parse_options() const noexcept
    {
        return parse_options_;
    }

    [[nodiscard]] const WorkflowModel& model() const noexcept
    {
        return model_;
    }

    static std::vector<std::string> find_state_references(
            const nlohmann::ordered_json& doc,
            const std::string& state_name
    );

    static std::vector<std::string> find_action_references(
            const nlohmann::ordered_json& doc,
            const std::string& action_name
    );

    static std::vector<std::string> find_condition_references(
            const nlohmann::ordered_json& doc,
            const std::string& condition_name
    );

    static bool apply_operation_to_document(
            nlohmann::ordered_json& doc,
            const AuthoringOperation& op,
            WorkflowErrors& out_error
    );

    void commit_candidate(
            nlohmann::ordered_json next_doc,
            std::string next_raw,
            WorkflowModel next_model
    );

private:
    nlohmann::ordered_json document_;
    std::string raw_json_;
    std::string sha256_;
    std::uint64_t revision_ = 0;
    WorkflowParseOptions parse_options_;
    WorkflowModel model_;
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_MODULE_AUTO_FIGHT_AUTHORING_EDITABLEWORKFLOW_H_
