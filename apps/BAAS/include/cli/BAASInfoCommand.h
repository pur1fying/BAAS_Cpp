#ifndef BAAS_CPP_APPS_BAAS_CLI_BAASINFOCOMMAND_H_
#define BAAS_CPP_APPS_BAAS_CLI_BAASINFOCOMMAND_H_

#include <filesystem>
#include <ostream>
#include <string>

#include <nlohmann/json.hpp>

#include "cli/BAASCliCore.h"
#include "core_defines.h"

BAAS_NAMESPACE_BEGIN

struct BAASInfoOptions {
    BAASJsonOutputOptions output;
    BAASProjectDirOptions project;
};

struct BAASInfoRuntimeContext {
    std::string version;
    std::string release_version;
    std::string commit;
    std::string platform;
    std::string ort_package_version;
    std::string ort_version;
    std::string resource_identity;
    std::filesystem::path resolved_project_dir;
    bool has_cuda = false;
    bool has_scrcpy = false;
    bool has_ocr_server = true;
    bool has_auto_fight = true;
    bool has_mcp = true;
};

[[nodiscard]] constexpr bool baas_compiled_feature_cuda() noexcept
{
#if defined(__CUDA__) || (defined(BAAS_CLI_HAS_CUDA) && BAAS_CLI_HAS_CUDA)
    return true;
#else
    return false;
#endif
}

[[nodiscard]] constexpr bool baas_compiled_feature_scrcpy() noexcept
{
#if defined(BAAS_DEVICE_ENABLE_SCRCPY) || (defined(BAAS_CLI_HAS_SCRCPY) && BAAS_CLI_HAS_SCRCPY)
    return true;
#else
    return false;
#endif
}

[[nodiscard]] const BAASCliCommandSpec& baas_info_command_spec() noexcept;

[[nodiscard]] BAASInfoRuntimeContext baas_default_info_context();

[[nodiscard]] bool baas_bind_info_options(
        const BAASCliParseResult& parsed,
        BAASInfoOptions& out,
        std::string& error
);

[[nodiscard]] nlohmann::json baas_build_info_json(
        const BAASInfoOptions& options,
        const BAASInfoRuntimeContext& context = baas_default_info_context()
);

[[nodiscard]] std::string baas_format_info_output(
        const BAASInfoOptions& options,
        const BAASInfoRuntimeContext& context = baas_default_info_context()
);

[[nodiscard]] int baas_run_info_command(
        const BAASInfoOptions& options,
        std::ostream& out,
        const BAASInfoRuntimeContext& context = baas_default_info_context()
);

BAAS_NAMESPACE_END

#endif // BAAS_CPP_APPS_BAAS_CLI_BAASINFOCOMMAND_H_
