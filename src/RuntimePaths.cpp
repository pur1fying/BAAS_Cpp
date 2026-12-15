#include "RuntimePaths.h"

#include <cstdint>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#elif defined(__APPLE__)
#include <mach-o/dyld.h>
#endif

BAAS_NAMESPACE_BEGIN

std::string path_to_utf8(const std::filesystem::path& path)
{
    const auto bytes = path.u8string();
    return std::string(bytes.begin(), bytes.end());
}

std::filesystem::path utf8_to_path(const std::string& value)
{
    return std::filesystem::path(std::u8string(value.begin(), value.end()));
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

BAAS_NAMESPACE_END
