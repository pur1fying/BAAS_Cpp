#include "utils.h"

#include <memory>

#include "BAASGlobals.h"
#include "BAASImageResource.h"
#include "config.h"
#include "feature/BAASFeature.h"
#include "log/BAASModuleLogger.h"
#include "ocr/BAASOCR.h"
#include "procedure/BAASProcedure.h"

BAAS_NAMESPACE_BEGIN

namespace {

const auto kLog = baas_get_logger("runtime.globals");

std::unique_ptr<BAASConfig> owned_config_name_change;
std::unique_ptr<BAASUserConfig> owned_config_template;

} // namespace

std::filesystem::path BAAS_AUTO_FIGHT_WORKFLOW_DIR;

std::filesystem::path BAAS_YOLO_MODEL_DIR;

void init_globals(
        const std::filesystem::path& project_dir,
        bool local_ocr,
        const BAASOcrRuntimeSettings* ocr_settings
)
{
    init_path(project_dir);

    const RuntimePaths& paths = runtime_paths();
    BAAS_AUTO_FIGHT_WORKFLOW_DIR = paths.workflow_dir;
    BAAS_YOLO_MODEL_DIR = paths.yolo_model_dir;

    log_git_info();

    BAAS_LOG_INFO(kLog, "runtime.project_dir", "path", BAAS_PROJECT_DIR);
    resource = BAASImageResource::get_instance();
    (void)BAASStaticConfig::get_shared();
    if (local_ocr) {
        if (ocr_settings != nullptr) {
            BAASOCR::shared().set_runtime_settings(*ocr_settings);
        } else {
            BAASOCR::shared().set_runtime_settings(
                    BAASOcrRuntimeSettings::load_or_default(paths)
            );
        }
        BAASOCR::shared().update_valid_languages();
    }
    BAASFeature::load();
    BAASProcedure::load();

    GameServer::init();

    owned_config_name_change = std::make_unique<BAASConfig>(CONFIG_TYPE_CONFIG_NAME_CHANGE);
    owned_config_template = std::make_unique<BAASUserConfig>(CONFIG_TYPE_DEFAULT_CONFIG);
    config_name_change = owned_config_name_change.get();
    config_template = owned_config_template.get();

    BAAS_LOG_INFO(kLog, "runtime.config_dir", "path", BAAS_CONFIG_DIR);
    if (!std::filesystem::exists(BAAS_CONFIG_DIR)) {
        BAAS_LOG_INFO(kLog, "runtime.config_dir_create", "path", BAAS_CONFIG_DIR);
        std::filesystem::create_directory(BAAS_CONFIG_DIR);
    }
}

void reset_globals() noexcept
{
    config_name_change = nullptr;
    config_template = nullptr;
    owned_config_template.reset();
    owned_config_name_change.reset();
    BAASProcedure::clear();
    BAASFeature::clear();
    if (resource != nullptr) {
        try {
            resource->clear();
        } catch (...) {
        }
    }
    GameServer::reset();
    BAASStaticConfig::reset();
}

BAAS_NAMESPACE_END
