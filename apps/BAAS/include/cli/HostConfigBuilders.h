#ifndef BAAS_CPP_CLI_HOSTCONFIGBUILDERS_H_
#define BAAS_CPP_CLI_HOSTCONFIGBUILDERS_H_

#include <filesystem>
#include <string>
#include <vector>

#include "cli/BAASCliCommandSpec.h"
#include "core_defines.h"
#include "host/BAASControlChannel.h"
#include "log/BAASLogTypes.h"

BAAS_NAMESPACE_BEGIN

[[nodiscard]] BAASLogConfig baas_make_log_config(
        const BAASLoggingOptions& opts,
        const std::filesystem::path& project_dir,
        const std::string& role,
        const std::string& run_id = {},
        const std::vector<std::string>& extra_redact_secrets = {}
);

[[nodiscard]] BAASControlChannelConfig baas_make_control_channel_config(
        const BAASControlHandleOptions& opts,
        const std::string& role
);

BAAS_NAMESPACE_END

#endif // BAAS_CPP_CLI_HOSTCONFIGBUILDERS_H_
