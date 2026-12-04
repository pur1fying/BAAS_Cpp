#include "utils.h"

#include "BAASGlobals.h"
#include "BAASImageResource.h"
#include "config.h"
#include "feature/BAASFeature.h"
#include "ocr/BAASOCR.h"
#include "procedure/BAASProcedure.h"
#include "utils/BAASSystemUtil.h"

BAAS_NAMESPACE_BEGIN

std::filesystem::path BAAS_AUTO_FIGHT_WORKFLOW_DIR;

std::filesystem::path BAAS_YOLO_MODEL_DIR;

void init_globals()
{
    BAASSystemUtil::initWinsock();
    init_path();

    const RuntimePaths& paths = runtime_paths();
    BAAS_AUTO_FIGHT_WORKFLOW_DIR = paths.workflow_dir;
    BAAS_YOLO_MODEL_DIR = paths.yolo_model_dir;

    BAASGlobalLogger = GlobalLogger::getGlobalLogger();
    log_git_info();

    BAASGlobalLogger->Path(BAAS_PROJECT_DIR);
    baas_ocr = BAASOCR::get_instance();
    resource = BAASImageResource::get_instance();
    static_config = BAASStaticConfig::getStaticConfig();
    BAASOCR::update_valid_languages();
    BAASFeature::load();
    BAASProcedure::load();

    GameServer::init();

    config_name_change = new BAASConfig(CONFIG_TYPE_CONFIG_NAME_CHANGE);
    config_template = new BAASUserConfig(CONFIG_TYPE_DEFAULT_CONFIG);
    default_global_setting = new BAASConfig(CONFIG_TYPE_DEFAULT_GLOBAL_SETTING);

    BAASGlobalLogger->sub_title("Config Dir");
    BAASGlobalLogger->Path(BAAS_CONFIG_DIR);
    if (!std::filesystem::exists(BAAS_CONFIG_DIR)) {
        BAASGlobalLogger->sub_title("Create Config Dir");
        std::filesystem::create_directory(BAAS_CONFIG_DIR);
    }
    BAASGlobalSetting::check_global_setting_exist();
    global_setting = BAASGlobalSetting::getGlobalSetting();
}

BAAS_NAMESPACE_END
