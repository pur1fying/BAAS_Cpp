#include "utils.h"

#include "BAASGlobals.h"
#include "BAASImageResource.h"
#include "config.h"
#include "feature/BAASFeature.h"
#include "log/BAASModuleLogger.h"
#include "ocr/BAASOCR.h"
#include "procedure/BAASProcedure.h"
#include "utils/BAASSystemUtil.h"

BAAS_NAMESPACE_BEGIN

namespace {

const auto kLog = baas_get_logger("runtime.globals");

} // namespace

std::filesystem::path BAAS_AUTO_FIGHT_WORKFLOW_DIR;

std::filesystem::path BAAS_YOLO_MODEL_DIR;

void init_globals(const std::filesystem::path& project_dir, bool local_ocr)
{
    BAASSystemUtil::initWinsock();
    init_path(project_dir);

    const RuntimePaths& paths = runtime_paths();
    BAAS_AUTO_FIGHT_WORKFLOW_DIR = paths.workflow_dir;
    BAAS_YOLO_MODEL_DIR = paths.yolo_model_dir;

    log_git_info();

    BAAS_LOG_INFO(kLog, "runtime.project_dir", "path", BAAS_PROJECT_DIR);
    resource = BAASImageResource::get_instance();
    static_config = BAASStaticConfig::getStaticConfig();
    if (local_ocr) {
        BAASOCR::shared().update_valid_languages();
    }
    BAASFeature::load();
    BAASProcedure::load();

    GameServer::init();

    config_name_change = new BAASConfig(CONFIG_TYPE_CONFIG_NAME_CHANGE);
    config_template = new BAASUserConfig(CONFIG_TYPE_DEFAULT_CONFIG);
    default_global_setting = std::make_unique<BAASConfig>(CONFIG_TYPE_DEFAULT_GLOBAL_SETTING);

    BAAS_LOG_INFO(kLog, "runtime.config_dir", "path", BAAS_CONFIG_DIR);
    if (!std::filesystem::exists(BAAS_CONFIG_DIR)) {
        BAAS_LOG_INFO(kLog, "runtime.config_dir_create", "path", BAAS_CONFIG_DIR);
        std::filesystem::create_directory(BAAS_CONFIG_DIR);
    }
    BAASGlobalSetting::check_global_setting_exist();
    global_setting = BAASGlobalSetting::getGlobalSetting();
}

BAAS_NAMESPACE_END
