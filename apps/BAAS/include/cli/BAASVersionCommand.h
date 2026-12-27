#ifndef BAAS_CPP_APPS_BAAS_CLI_BAASVERSIONCOMMAND_H_
#define BAAS_CPP_APPS_BAAS_CLI_BAASVERSIONCOMMAND_H_

#include <ostream>
#include <string>

#include <nlohmann/json.hpp>

#include "cli/BAASCliCore.h"
#include "core_defines.h"

BAAS_NAMESPACE_BEGIN

struct BAASVersionOptions {
    BAASJsonOutputOptions output;
};

struct BAASVersionIdentity {
    std::string version;
    std::string commit;
    std::string platform;
    std::string ort_package_version;
};

[[nodiscard]] const BAASCliCommandSpec& baas_version_command_spec() noexcept;

[[nodiscard]] BAASVersionIdentity baas_default_version_identity();

[[nodiscard]] bool baas_bind_version_options(
        const BAASCliParseResult& parsed,
        BAASVersionOptions& out,
        std::string& error
);

[[nodiscard]] nlohmann::json baas_build_version_json(
        const BAASVersionIdentity& identity = baas_default_version_identity()
);

[[nodiscard]] std::string baas_format_version_output(
        const BAASVersionOptions& options,
        const BAASVersionIdentity& identity = baas_default_version_identity()
);

[[nodiscard]] int baas_run_version_command(
        const BAASVersionOptions& options,
        std::ostream& out,
        const BAASVersionIdentity& identity = baas_default_version_identity()
);

BAAS_NAMESPACE_END

#endif // BAAS_CPP_APPS_BAAS_CLI_BAASVERSIONCOMMAND_H_
