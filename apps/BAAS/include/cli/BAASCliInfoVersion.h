#ifndef BAAS_CPP_CLI_BAASCLIINFOVERSION_H_
#define BAAS_CPP_CLI_BAASCLIINFOVERSION_H_

#include <filesystem>
#include <ostream>
#include <string>

#include <nlohmann/json.hpp>

#include "cli/BAASCliCore.h"
#include "core_defines.h"

BAAS_NAMESPACE_BEGIN

struct BAASVersionOptions { BAASJsonOutputOptions output; };

struct BAASVersionIdentity {
    std::string version;
    std::string commit;
    std::string platform;
    std::string ort_package_version;
};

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

// Out-of-line compiled feature probes (avoids inline macro ODR hazards across targets).
[[nodiscard]] bool baas_compiled_feature_cuda() noexcept;
[[nodiscard]] bool baas_compiled_feature_scrcpy() noexcept;

[[nodiscard]] const BAASCliCommandSpec& baas_version_command_spec() noexcept;
[[nodiscard]] const BAASCliCommandSpec& baas_info_command_spec() noexcept;

[[nodiscard]] BAASVersionIdentity baas_default_version_identity();
[[nodiscard]] BAASInfoRuntimeContext baas_default_info_context();

[[nodiscard]] bool baas_bind_version_options(const BAASCliParseResult& parsed, BAASVersionOptions& out, std::string& error);
[[nodiscard]] std::string baas_format_version_output(const BAASVersionOptions& options, const BAASVersionIdentity& identity = baas_default_version_identity());
[[nodiscard]] int baas_run_version_command(const BAASVersionOptions& options, std::ostream& out, const BAASVersionIdentity& identity = baas_default_version_identity());

[[nodiscard]] bool baas_bind_info_options(const BAASCliParseResult& parsed, BAASInfoOptions& out, std::string& error);
[[nodiscard]] nlohmann::json baas_build_info_json(const BAASInfoOptions& options, const BAASInfoRuntimeContext& context = baas_default_info_context());
[[nodiscard]] std::string baas_format_info_output(const BAASInfoOptions& options, const BAASInfoRuntimeContext& context = baas_default_info_context());
[[nodiscard]] int baas_run_info_command(const BAASInfoOptions& options, std::ostream& out, const BAASInfoRuntimeContext& context = baas_default_info_context());

BAAS_NAMESPACE_END

#endif // BAAS_CPP_CLI_BAASCLIINFOVERSION_H_
