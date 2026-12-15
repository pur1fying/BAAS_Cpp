#include "cli/VersionCommand.h"

#include <iostream>

#include <nlohmann/json.hpp>

#include "BAAS_version.h"

BAAS_NAMESPACE_BEGIN

int run_version_command(bool json_output)
{
    if (!json_output) {
        std::cout << BAAS_VERSION << '\n';
        return 0;
    }
    const nlohmann::json report = {
        {"schema_version", 1},
        {"version", BAAS_VERSION},
        {"release_version", "v" BAAS_VERSION},
        {"commit", GIT_HASH},
        {"platform", BAAS_PLATFORM_ID},
        {"ort_package_version", BAAS_ORT_PACKAGE_VERSION}
    };
    std::cout << report.dump() << '\n';
    return 0;
}

BAAS_NAMESPACE_END
