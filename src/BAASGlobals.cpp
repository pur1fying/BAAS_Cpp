#include "BAASGlobals.h"

#include "BAASExceptions.h"
#include "BAAS_version.h"
#include "log/BAASModuleLogger.h"
#include "utils/BAASTextUtil.h"

BAAS_NAMESPACE_BEGIN

namespace {

const auto kLog = baas_get_logger("runtime.globals");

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
    scrcpyJarName = g_runtime_paths.scrcpy_jar_name;
    scrcpyJarPath = g_runtime_paths.scrcpy_jar_path;
    scrcpyJar_REMOTE_DIR = g_runtime_paths.scrcpy_jar_remote_dir;
}

void log_git_info()
{
    BAAS_LOG_INFO(
            kLog,
            "build.info",
            "version",
            BAAS_VERSION,
            "branch",
            GIT_BRANCH,
            "hash",
            GIT_HASH,
            "commit_date",
            GIT_COMMIT_DATE,
            "author",
            GIT_COMMIT_AUTHOR,
            "commit",
            GIT_COMMIT_TITLE,
            "build_time",
            BUILD_TIME
    );
}

void init_path(const std::filesystem::path& res_dir)
{
    if (!res_dir.empty() && !std::filesystem::exists(res_dir)) {
        throw PathError(
                "Resource directory [ " + BAASTextUtil::path_to_utf8(res_dir) + " ] not exist."
        );
    }
    apply_runtime_paths(RuntimePaths::from_project_dir(res_dir));
}

BAAS_NAMESPACE_END
