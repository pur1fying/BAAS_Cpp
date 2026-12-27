#ifndef BAAS_CPP_APPS_BAAS_CLI_BAASFIGHTCOMMAND_H_
#define BAAS_CPP_APPS_BAAS_CLI_BAASFIGHTCOMMAND_H_

#include <string>

#include "cli/BAASCliCore.h"
#include "core_defines.h"

BAAS_NAMESPACE_BEGIN

struct BAASFightOptions {
    BAASProjectDirOptions project;
    BAASLoggingOptions logging;
    BAASSupervisionOptions supervision;
    BAASControlHandleOptions control;
    BAASOcrClientOptions ocr_client;
    std::string run_config = "default_config";
    std::string workflow_name;
    std::string workflow_file;
    std::string workflow_id;
    std::string run_id;
    std::string event_stream;
    bool skip_enter_fight = false;
};

[[nodiscard]] const BAASCliCommandSpec& baas_fight_command_spec() noexcept;

[[nodiscard]] bool baas_bind_fight_options(
        const BAASCliParseResult& parsed,
        BAASFightOptions& out,
        std::string& error
);

BAAS_NAMESPACE_END

#endif // BAAS_CPP_APPS_BAAS_CLI_BAASFIGHTCOMMAND_H_
