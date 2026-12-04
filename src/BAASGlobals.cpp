#include "BAASGlobals.h"

#include "BAASExceptions.h"
#include "BAASLogger.h"
#include "BAAS_version.h"

BAAS_NAMESPACE_BEGIN

namespace {

RuntimePaths g_runtime_paths;

} // namespace

std::filesystem::path BAAS_PROJECT_DIR;

std::filesystem::path BAAS_CONFIG_DIR;

std::filesystem::path BAAS_RESOURCE_DIR;

std::filesystem::path BAAS_IMAGE_RESOURCE_DIR;

std::filesystem::path BAAS_FEATURE_DIR;

std::filesystem::path BAAS_PROCEDURE_DIR;

std::filesystem::path BAAS_OCR_MODEL_DIR;

std::filesystem::path scrcpyJarPath;

std::filesystem::path scrcpyJar_REMOTE_DIR;

std::string scrcpyJarName;

std::filesystem::path BAAS_OUTPUT_DIR;

std::filesystem::path DEVELOPER_PROJECT_DIR;

std::string CURRENT_TIME_STRING;

const RuntimePaths& runtime_paths() noexcept
{
    return g_runtime_paths;
}

void apply_runtime_paths(const RuntimePaths& paths)
{
    g_runtime_paths = paths;
    BAAS_PROJECT_DIR = g_runtime_paths.project_dir;
    BAAS_OUTPUT_DIR = g_runtime_paths.output_dir;
    BAAS_CONFIG_DIR = g_runtime_paths.config_dir;
    BAAS_RESOURCE_DIR = g_runtime_paths.resource_dir;
    BAAS_IMAGE_RESOURCE_DIR = g_runtime_paths.image_resource_dir;
    BAAS_FEATURE_DIR = g_runtime_paths.feature_dir;
    BAAS_PROCEDURE_DIR = g_runtime_paths.procedure_dir;
    BAAS_OCR_MODEL_DIR = g_runtime_paths.ocr_model_dir;
    DEVELOPER_PROJECT_DIR = g_runtime_paths.developer_project_dir;
    scrcpyJarName = g_runtime_paths.scrcpy_jar_name;
    scrcpyJarPath = g_runtime_paths.scrcpy_jar_path;
    scrcpyJar_REMOTE_DIR = g_runtime_paths.scrcpy_jar_remote_dir;
}

void log_git_info()
{
    if (BAASGlobalLogger == nullptr) {
        return;
    }
    BAASGlobalLogger->BAASInfo("BAAS     VERSION : " + std::string(BAAS_VERSION));
    BAASGlobalLogger->sub_title("Build Info");
    BAASGlobalLogger->BAASInfo("Branch      : " + std::string(GIT_BRANCH));
    BAASGlobalLogger->BAASInfo("Hash        : " + std::string(GIT_HASH));
    BAASGlobalLogger->BAASInfo(
            "Author      : " + std::string(GIT_COMMIT_DATE) +
            " <" + std::string(GIT_COMMIT_AUTHOR) + ">"
    );
    BAASGlobalLogger->BAASInfo("Commit      : " + std::string(GIT_COMMIT_TITLE));
    BAASGlobalLogger->BAASInfo("Build time  : " + std::string(BUILD_TIME));
}

void init_path(const std::filesystem::path& res_dir)
{
    if (!res_dir.empty() && !std::filesystem::exists(res_dir)) {
        throw PathError("Resource directory [ " + res_dir.string() + " ] not exist.");
    }
    apply_runtime_paths(RuntimePaths::from_project_dir(res_dir));
}

BAAS_NAMESPACE_END
