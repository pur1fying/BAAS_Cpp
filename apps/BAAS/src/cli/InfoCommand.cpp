#include "cli/InfoCommand.h"

#include <filesystem>
#include <fstream>
#include <iostream>

#include <nlohmann/json.hpp>
#include <onnxruntime/onnxruntime_c_api.h>

#include "BAAS_version.h"
#include "RuntimePaths.h"
#include "module/auto_fight/workflow/WorkflowResources.h"

BAAS_NAMESPACE_BEGIN

int run_info_command(const CliRequest& request)
{
    const auto root = RuntimePaths::resolve_project_dir(utf8_to_path(request.value("--project-dir")));
    const auto paths = RuntimePaths::from_project_dir(root);
    nlohmann::json languages = nlohmann::json::array();
    std::ifstream config(paths.resource_dir / "static.json", std::ios::binary);
    if (config) {
        const auto data = nlohmann::json::parse(config);
        for (const auto& [lang, model] : data.at("ocr_model_name").items()) {
            bool installed = true;
            for (const auto& key : {"det", "rec", "dict"}) {
                const auto file = model.value(key, "");
                if (file.empty() && std::string(key) == "det") {
                    continue;
                }
                installed = installed && std::filesystem::is_regular_file(paths.ocr_model_dir / utf8_to_path(file));
            }
            if (installed) {
                languages.push_back(lang);
            }
        }
    }
#ifdef __CUDA__
    constexpr bool cuda = true;
#else
    constexpr bool cuda = false;
#endif
    const nlohmann::json report = {
        {"schema_version", 1},
        {"protocol_version", 1},
        {"version", BAAS_VERSION},
        {"release_version", "v" BAAS_VERSION},
        {"commit", GIT_HASH},
        {"resource_identity", workflow_resources().identity},
        {"platform", BAAS_PLATFORM_ID},
        {"ort_version", OrtGetApiBase()->GetVersionString()},
        {"ort_package_version", BAAS_ORT_PACKAGE_VERSION},
        {"project_dir", path_to_utf8(root)},
        {"compiled_features", {{"cuda", cuda}, {"scrcpy", true}, {"ocr_server", true},
                               {"auto_fight", true}, {"mcp", true}}},
        {"capabilities", {"fight.contract_a.v1", "fight.remote_ocr.v1", "mcp.v1", "ocr.serve.v1", "ocr.http.v1",
                          "ocr.health.v1", "ocr.shm.v1", "ocr.priority.v1", "ocr.auth_token.v1"}},
        {"assets", {{"yolo_models_present", std::filesystem::is_regular_file(paths.yolo_model_dir / "best.onnx")}}},
        {"ocr_languages", languages}
    };
    std::cout << report.dump(request.options.contains("--json") ? -1 : 2) << '\n';
    return 0;
}

BAAS_NAMESPACE_END
