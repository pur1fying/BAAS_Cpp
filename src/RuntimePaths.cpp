#include "RuntimePaths.h"

#include <cstdint>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#elif defined(__APPLE__)
#include <mach-o/dyld.h>
#endif

#include "utils/BAASTextUtil.h"

BAAS_NAMESPACE_BEGIN

std::string path_to_utf8(const std::filesystem::path& path)
{
    return BAASTextUtil::path_to_utf8(path);
}

std::filesystem::path utf8_to_path(const std::string& value)
{
    return BAASTextUtil::utf8_to_path(value);
}

namespace {

std::filesystem::path executable_file()
{
#ifdef _WIN32
    std::vector<wchar_t> buffer(32768);
    const auto size = GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
    if (size > 0 && size < buffer.size()) {
        return std::wstring(buffer.data(), size);
    }
#elif defined(__APPLE__)
    std::uint32_t size = 0;
    _NSGetExecutablePath(nullptr, &size);
    std::vector<char> buffer(size);
    if (_NSGetExecutablePath(buffer.data(), &size) == 0) {
        return std::filesystem::canonical(buffer.data());
    }
#else
    std::error_code error;
    const auto path = std::filesystem::read_symlink("/proc/self/exe", error);
    if (!error) {
        return path;
    }
#endif
    return {};
}

} // namespace

std::filesystem::path RuntimePaths::resolve_project_dir(const std::filesystem::path& explicit_dir)
{
    if (!explicit_dir.empty()) {
        return std::filesystem::absolute(explicit_dir).lexically_normal();
    }
    const auto directory = executable_file().parent_path();
    if (!directory.empty() && std::filesystem::is_regular_file(directory / "resource/static.json")) {
        return directory;
    }
    return std::filesystem::current_path();
}

RuntimePaths RuntimePaths::from_project_dir(const std::filesystem::path& base_dir)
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
    paths.scrcpy_jar_name = "scrcpy-server.jar";
    paths.scrcpy_jar_path = paths.resource_dir / "bin" / "scrcpy" / paths.scrcpy_jar_name;
#ifdef _WIN32
    paths.adb_path = paths.resource_dir / "bin" / "Windows" / "platform-tools" / "adb.exe";
#elif defined(__APPLE__)
    paths.adb_path = paths.resource_dir / "bin" / "MacOS" / "platform-tools" / "adb";
#else
    paths.adb_path = paths.resource_dir / "bin" / "Linux" / "platform-tools" / "adb";
#endif
    paths.scrcpy_jar_remote_dir = "/data/local/tmp/" + paths.scrcpy_jar_name;
    return paths;
}

BAAS_NAMESPACE_END
