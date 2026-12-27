#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#include <iostream>
#include <string>

#include "cli/BAASCliArgs.h"
#include "module/auto_fight/workflow/WorkflowCheckCli.h"

#ifndef BAAS_GIT_COMMIT
#define BAAS_GIT_COMMIT "unknown"
#endif

int main(int argc, char** argv)
{
#ifdef _WIN32
    SetConsoleOutputCP(CP_UTF8);
    SetConsoleCP(CP_UTF8);
#endif

    const baas::BAASCliArgCollectResult collected = baas::baas_collect_utf8_args(argc, argv);
    if (!collected.ok) {
        std::cerr << collected.error_message << '\n';
        return 1;
    }

    return baas::run_workflow_check_cli(
            collected.args,
            std::string(BAAS_GIT_COMMIT),
            "baas_workflow_check"
    );
}
