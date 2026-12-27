#include "cli/BAASInfoCommand.h"

#include <array>
#include <fstream>
#include <system_error>

#if __has_include("BAAS_version.h")
#include "BAAS_version.h"
#endif
#include "cli/BAASCliRegistry.h"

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

constexpr std::array<BAASCliOptionSpec, 2> kInfoOptions = {
    kBAASOptJson,
    kBAASOptProjectDir
};

constexpr BAASCliCommandSpec kInfoCommandSpec = {
    .id = "info",
    .name = "info",
    .full_path = "info",
    .summary = "Inspect runtime identity, capabilities, and installed resources",
    .description = "Query BAAS_APP build identity, protocol capabilities, compiled features, and local assets.",
    .options = kInfoOptions,
    .cli_error_exit_code = 2
};

nlohmann::json detect_installed_ocr_languages(const std::filesystem::path& project_dir)
{
    nlohmann::json languages = nlohmann::json::array();
    const std::filesystem::path resource_dir = project_dir / "resource";
    const std::filesystem::path ocr_model_dir = resource_dir / "ocr_models";
    std::ifstream config(resource_dir / "static.json", std::ios::binary);
    if (!config.is_open()) {
        return languages;
    }

    const nlohmann::json data = nlohmann::json::parse(config, nullptr, false);
    if (data.is_discarded() || !data.is_object() || !data.contains("ocr_model_name") ||
        !data.at("ocr_model_name").is_object()) {
        return languages;
    }

    for (const auto& [lang, model] : data.at("ocr_model_name").items()) {
        if (!model.is_object()) {
            continue;
        }
        bool installed = true;
        for (const std::string_view key : {"det", "rec", "dict"}) {
            const auto it = model.find(std::string(key));
            if (it == model.end()) {
                if (key == "det") {
                    continue;
                }
                installed = false;
                break;
            }
            if (!it->is_string()) {
                installed = false;
                break;
            }
            const std::string file = it->get<std::string>();
            if (file.empty() && key == "det") {
                continue;
            }
            std::filesystem::path rel_path;
            std::error_code ec;
            if (file.empty() ||
                !baas_cli_try_utf8_to_path(file, rel_path) ||
                !std::filesystem::is_regular_file(ocr_model_dir / rel_path, ec)) {
                installed = false;
                break;
            }
        }
        if (installed) {
            languages.push_back(lang);
        }
    }
    return languages;
}

} // namespace

const BAASCliCommandSpec& baas_info_command_spec() noexcept
{
    return kInfoCommandSpec;
}

BAASInfoRuntimeContext baas_default_info_context()
{
    return BAASInfoRuntimeContext{
        .version = BAAS_VERSION,
        .release_version = std::string("v") + BAAS_VERSION,
        .commit = GIT_HASH,
        .platform = BAAS_PLATFORM_ID,
        .ort_package_version = BAAS_ORT_PACKAGE_VERSION,
        .ort_version = {},
        .resource_identity = {},
        .resolved_project_dir = {},
        .has_cuda = baas_compiled_feature_cuda(),
        .has_scrcpy = baas_compiled_feature_scrcpy(),
        .has_ocr_server = true,
        .has_auto_fight = true,
        .has_mcp = true
    };
}

bool baas_bind_info_options(
        const BAASCliParseResult& parsed,
        BAASInfoOptions& out,
        std::string& error
)
{
    if (!parsed.ok() || parsed.command_id != "info") {
        error = "Parse result does not target the info command";
        return false;
    }
    out = {};
    baas_bind_json_output_options(parsed, out.output);
    baas_bind_project_dir_options(parsed, out.project);
    return true;
}

nlohmann::json baas_build_info_json(
        const BAASInfoOptions& options,
        const BAASInfoRuntimeContext& context
)
{
    std::filesystem::path root = context.resolved_project_dir;
    if (root.empty()) {
        std::filesystem::path explicit_dir;
        if (!options.project.project_dir.empty()) {
            (void)baas_cli_try_utf8_to_path(options.project.project_dir, explicit_dir);
        }
        root = baas_cli_resolve_project_dir(explicit_dir);
    }

    nlohmann::json capabilities = nlohmann::json::array();
    for (const std::string_view cap : BAASCliRegistry::collect_capabilities()) {
        capabilities.push_back(std::string(cap));
    }

    nlohmann::json commands = nlohmann::json::array();
    for (const std::string_view cmd : BAASCliRegistry::collect_leaf_command_paths()) {
        commands.push_back(std::string(cmd));
    }

    std::error_code ec;
    const bool yolo_present = std::filesystem::is_regular_file(
            root / "resource" / "yolo_models" / "best.onnx",
            ec
    );

    return nlohmann::json{
        {"schema_version", 1},
        {"protocol_version", 1},
        {"version", context.version},
        {"release_version", context.release_version},
        {"commit", context.commit},
        {"resource_identity", context.resource_identity},
        {"platform", context.platform},
        {"ort_version", context.ort_version},
        {"ort_package_version", context.ort_package_version},
        {"project_dir", baas_cli_path_to_utf8(root)},
        {"compiled_features", {
            {"cuda", context.has_cuda},
            {"scrcpy", context.has_scrcpy},
            {"ocr_server", context.has_ocr_server},
            {"auto_fight", context.has_auto_fight},
            {"mcp", context.has_mcp}
        }},
        {"capabilities", std::move(capabilities)},
        {"commands", std::move(commands)},
        {"assets", {{"yolo_models_present", yolo_present}}},
        {"ocr_languages", detect_installed_ocr_languages(root)}
    };
}

std::string baas_format_info_output(
        const BAASInfoOptions& options,
        const BAASInfoRuntimeContext& context
)
{
    const nlohmann::json report = baas_build_info_json(options, context);
    return report.dump(options.output.json ? -1 : 2) + "\n";
}

int baas_run_info_command(
        const BAASInfoOptions& options,
        std::ostream& out,
        const BAASInfoRuntimeContext& context
)
{
    out << baas_format_info_output(options, context);
    return 0;
}

BAAS_NAMESPACE_END
