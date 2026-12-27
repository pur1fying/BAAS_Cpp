#include "cli/BAASVersionCommand.h"

#include <array>

#if __has_include("BAAS_version.h")
#include "BAAS_version.h"
#endif

#ifndef BAAS_VERSION
#define BAAS_VERSION "0.0.0-dev"
#endif
#ifndef GIT_HASH
#define GIT_HASH "unknown"
#endif
#ifndef BAAS_PLATFORM_ID
#define BAAS_PLATFORM_ID "unknown"
#endif
#ifndef BAAS_ORT_PACKAGE_VERSION
#define BAAS_ORT_PACKAGE_VERSION "unknown"
#endif

BAAS_NAMESPACE_BEGIN

namespace {

constexpr std::array<std::string_view, 2> kVersionAliases = {
    "--version",
    "-V"
};

constexpr std::array<BAASCliOptionSpec, 1> kVersionOptions = {
    kBAASOptJson
};

constexpr BAASCliCommandSpec kVersionCommandSpec = {
    .id = "version",
    .name = "version",
    .full_path = "version",
    .summary = "Show release version and build identity",
    .description = "Display BAAS_APP release version metadata (legacy aliases: --version, -V).",
    .aliases = kVersionAliases,
    .options = kVersionOptions,
    .cli_error_exit_code = 2,
    .supports_legacy_flag = true
};

} // namespace

const BAASCliCommandSpec& baas_version_command_spec() noexcept
{
    return kVersionCommandSpec;
}

BAASVersionIdentity baas_default_version_identity()
{
    return BAASVersionIdentity{
        .version = BAAS_VERSION,
        .commit = GIT_HASH,
        .platform = BAAS_PLATFORM_ID,
        .ort_package_version = BAAS_ORT_PACKAGE_VERSION
    };
}

bool baas_bind_version_options(
        const BAASCliParseResult& parsed,
        BAASVersionOptions& out,
        std::string& error
)
{
    if (!parsed.ok() || parsed.command_id != "version") {
        error = "Parse result does not target the version command";
        return false;
    }
    out = {};
    baas_bind_json_output_options(parsed, out.output);
    return true;
}

nlohmann::json baas_build_version_json(const BAASVersionIdentity& identity)
{
    return nlohmann::json{
        {"schema_version", 1},
        {"version", identity.version},
        {"release_version", "v" + identity.version},
        {"commit", identity.commit},
        {"platform", identity.platform},
        {"ort_package_version", identity.ort_package_version}
    };
}

std::string baas_format_version_output(
        const BAASVersionOptions& options,
        const BAASVersionIdentity& identity
)
{
    if (!options.output.json) {
        return identity.version + "\n";
    }
    return baas_build_version_json(identity).dump() + "\n";
}

int baas_run_version_command(
        const BAASVersionOptions& options,
        std::ostream& out,
        const BAASVersionIdentity& identity
)
{
    out << baas_format_version_output(options, identity);
    return 0;
}

BAAS_NAMESPACE_END
