#ifndef BAAS_CPP_BAASGLOBALS_H_
#define BAAS_CPP_BAASGLOBALS_H_

#include <filesystem>
#include <string>

#include "RuntimePaths.h"
#include "core_defines.h"

BAAS_NAMESPACE_BEGIN

extern std::filesystem::path BAAS_PROJECT_DIR;

extern std::filesystem::path BAAS_CONFIG_DIR;

extern std::filesystem::path BAAS_RESOURCE_DIR;

extern std::filesystem::path BAAS_IMAGE_RESOURCE_DIR;

extern std::filesystem::path BAAS_FEATURE_DIR;

extern std::filesystem::path BAAS_PROCEDURE_DIR;

extern std::filesystem::path BAAS_OCR_MODEL_DIR;

extern std::filesystem::path scrcpyJarPath;

extern std::filesystem::path scrcpyJar_REMOTE_DIR;

extern std::string scrcpyJarName;

extern std::filesystem::path BAAS_OUTPUT_DIR;

extern std::filesystem::path DEVELOPER_PROJECT_DIR;

extern std::string CURRENT_TIME_STRING;

const RuntimePaths& runtime_paths() noexcept;

void apply_runtime_paths(const RuntimePaths& paths);

void log_git_info();

void init_path(const std::filesystem::path& res_dir = {});

BAAS_NAMESPACE_END

#endif // BAAS_CPP_BAASGLOBALS_H_
