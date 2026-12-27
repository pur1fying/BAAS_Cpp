#ifndef BAAS_CPP_MODULE_AUTO_FIGHT_WORKFLOW_WORKFLOWCHECKCLI_H_
#define BAAS_CPP_MODULE_AUTO_FIGHT_WORKFLOW_WORKFLOWCHECKCLI_H_

#include <string>
#include <vector>

#include "core_defines.h"

BAAS_NAMESPACE_BEGIN

struct WorkflowCheckRunOptions {
    std::string server;
    std::string language;
    std::string error_mode = "all";
    bool use_stdin = false;
    std::string workflow_file;
};

int run_workflow_check(
        const WorkflowCheckRunOptions& options,
        const std::string& baas_cpp_commit
);

int run_workflow_check_cli(
        const std::vector<std::string>& args,
        const std::string& baas_cpp_commit,
        const std::string& command_label = "baas_workflow_check"
);

BAAS_NAMESPACE_END

#endif // BAAS_CPP_MODULE_AUTO_FIGHT_WORKFLOW_WORKFLOWCHECKCLI_H_
