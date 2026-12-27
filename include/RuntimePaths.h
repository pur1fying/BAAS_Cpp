#ifndef BAAS_CPP_RUNTIMEPATHS_H_
#define BAAS_CPP_RUNTIMEPATHS_H_

#include <filesystem>
#include <string>
#include <string_view>

#include "core_defines.h"

BAAS_NAMESPACE_BEGIN

std::string path_to_utf8(const std::filesystem::path& path);
std::filesystem::path utf8_to_path(std::string_view value);

struct RuntimePaths {
    static std::filesystem::path resolve_project_dir(const std::filesystem::path& explicit_dir);

    std::filesystem::path project_dir;
    std::filesystem::path resource_dir;
    std::filesystem::path config_dir;
    std::filesystem::path output_dir;
    std::filesystem::path workflow_dir;
    std::filesystem::path ocr_model_dir;
    std::filesystem::path yolo_model_dir;
    std::filesystem::path image_resource_dir;
    std::filesystem::path feature_dir;
    std::filesystem::path procedure_dir;
    std::filesystem::path scrcpy_jar_path;
    std::filesystem::path adb_path;
    std::filesystem::path scrcpy_jar_remote_dir;
    std::string scrcpy_jar_name;

    static RuntimePaths from_project_dir(const std::filesystem::path& base_dir = {});
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_RUNTIMEPATHS_H_
