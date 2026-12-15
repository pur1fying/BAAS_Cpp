#ifndef BAAS_CPP_RUNTIMEPATHS_H_
#define BAAS_CPP_RUNTIMEPATHS_H_

#include <filesystem>
#include <string>

#include "core_defines.h"

BAAS_NAMESPACE_BEGIN

std::string path_to_utf8(const std::filesystem::path& path);
std::filesystem::path utf8_to_path(const std::string& value);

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
    std::filesystem::path developer_project_dir;
    std::filesystem::path scrcpy_jar_path;
    std::filesystem::path adb_path;
    std::filesystem::path scrcpy_jar_remote_dir;
    std::string scrcpy_jar_name;

    static RuntimePaths from_project_dir(const std::filesystem::path& base_dir = {})
    {
        RuntimePaths paths;
        paths.project_dir = base_dir.empty() ? std::filesystem::current_path() : base_dir;
        paths.output_dir = paths.project_dir / "output";
        paths.config_dir = paths.project_dir / "config";
        paths.resource_dir = paths.project_dir / "resource";
        paths.workflow_dir = paths.resource_dir / "auto_fight_workflow";
        paths.ocr_model_dir = paths.resource_dir / "ocr_models";
        paths.yolo_model_dir = paths.resource_dir / "yolo_models";
        paths.image_resource_dir = paths.resource_dir / "image";
        paths.feature_dir = paths.resource_dir / "feature";
        paths.procedure_dir = paths.resource_dir / "procedure";
        paths.developer_project_dir = paths.project_dir.parent_path().parent_path();
        paths.scrcpy_jar_name = "scrcpy-server.jar";
        paths.scrcpy_jar_path = paths.resource_dir / "bin" / "scrcpy" / paths.scrcpy_jar_name;
#ifdef _WIN32
        paths.adb_path = paths.resource_dir / "platform-tools" / "adb.exe";
#else
        paths.adb_path = paths.resource_dir / "platform-tools" / "adb";
#endif
        paths.scrcpy_jar_remote_dir = "/data/local/tmp/" + paths.scrcpy_jar_name;
        return paths;
    }
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_RUNTIMEPATHS_H_
