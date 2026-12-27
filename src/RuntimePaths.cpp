#include "RuntimePaths.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#elif defined(__APPLE__)
#include <mach-o/dyld.h>
#endif

#include <array>
#include <cstdint>
#include <system_error>
#include <vector>

#include "utils/BAASTextUtil.h"

BAAS_NAMESPACE_BEGIN

std::string path_to_utf8(const std::filesystem::path& path)
{
    return BAASTextUtil::path_to_utf8(path);
}

std::filesystem::path utf8_to_path(std::string_view value)
{
    return BAASTextUtil::utf8_to_path(value);
}

namespace {

std::filesystem::path compute_executable_file()
{
#ifdef _WIN32
    std::array<wchar_t, MAX_PATH> stack_buf{};
    DWORD size = GetModuleFileNameW(
            nullptr,
            stack_buf.data(),
            static_cast<DWORD>(stack_buf.size())
    );
    if (size > 0 && size < stack_buf.size()) {
        return std::filesystem::path(std::wstring(stack_buf.data(), size));
    }
    if (size == stack_buf.size()) {
        std::vector<wchar_t> buffer(32768);
        size = GetModuleFileNameW(
                nullptr,
                buffer.data(),
                static_cast<DWORD>(buffer.size())
        );
        if (size > 0 && size < buffer.size()) {
            return std::filesystem::path(std::wstring(buffer.data(), size));
        }
    }
#elif defined(__APPLE__)
    std::uint32_t size = 0;
    _NSGetExecutablePath(nullptr, &size);
    if (size > 0) {
        std::vector<char> buffer(size);
        if (_NSGetExecutablePath(buffer.data(), &size) == 0) {
            std::error_code ec;
            const auto resolved = std::filesystem::canonical(buffer.data(), ec);
            if (!ec && !resolved.empty()) {
                return resolved;
            }
            return std::filesystem::path(buffer.data());
        }
    }
#else
    std::error_code ec;
    const auto path = std::filesystem::read_symlink("/proc/self/exe", ec);
    if (!ec) {
        return path;
    }
#endif
    return {};
}

const std::filesystem::path& executable_file()
{
    static const std::filesystem::path kCachedPath = compute_executable_file();
    return kCachedPath;
}

} // namespace

std::filesystem::path RuntimePaths::resolve_project_dir(const std::filesystem::path& explicit_dir)
{
    std::error_code ec;
    if (!explicit_dir.empty()) {
        const auto abs = std::filesystem::absolute(explicit_dir, ec);
        return (!ec ? abs : explicit_dir).lexically_normal();
    }
    const auto directory = executable_file().parent_path();
    if (!directory.empty()) {
        const auto marker = directory / "resource" / "static.json";
        if (std::filesystem::is_regular_file(marker, ec) && !ec) {
            return directory;
        }
        ec.clear();
    }
    const auto cwd = std::filesystem::current_path(ec);
    if (!ec) {
        return cwd;
    }
    return !directory.empty() ? directory : std::filesystem::path(".");
}

RuntimePaths RuntimePaths::from_project_dir(const std::filesystem::path& base_dir)
{
    RuntimePaths paths;
    paths.project_dir = base_dir.empty()
            ? resolve_project_dir({})
            : base_dir.lexically_normal();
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
#ifdef _WIN32
    paths.scrcpy_jar_path = paths.resource_dir / L"bin\\scrcpy\\scrcpy-server.jar";
    paths.adb_path = paths.resource_dir / L"bin\\Windows\\platform-tools\\adb.exe";
#elif defined(__APPLE__)
    paths.scrcpy_jar_path = paths.resource_dir / "bin/scrcpy/scrcpy-server.jar";
    paths.adb_path = paths.resource_dir / "bin/MacOS/platform-tools/adb";
#else
    paths.scrcpy_jar_path = paths.resource_dir / "bin/scrcpy/scrcpy-server.jar";
    paths.adb_path = paths.resource_dir / "bin/Linux/platform-tools/adb";
#endif
    paths.scrcpy_jar_remote_dir = "/data/local/tmp/" + paths.scrcpy_jar_name;
    return paths;
}

BAAS_NAMESPACE_END
