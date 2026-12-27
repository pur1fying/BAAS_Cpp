#include <cstdlib>
#include <filesystem>
#include <string>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <array>

#include <windows.h>
#else
#include <csignal>
#endif

#include "host/BAASCrashReport.h"
#include "log/BAASLogSystem.h"

namespace {

bool has_ipc_token_env() noexcept
{
#ifdef _WIN32
    char* raw = nullptr;
    std::size_t len = 0;
    if (_dupenv_s(&raw, &len, "BAAS_IPC_TOKEN") != 0 || raw == nullptr) {
        return false;
    }
    const bool present = (*raw != '\0');
    std::free(raw);
    return present;
#else
    const char* raw = std::getenv("BAAS_IPC_TOKEN");
    return raw != nullptr && *raw != '\0';
#endif
}

#ifdef _WIN32
std::filesystem::path local_app_data_dir()
{
    wchar_t* raw = nullptr;
    std::size_t len = 0;
    if (_wdupenv_s(&raw, &len, L"LOCALAPPDATA") != 0 || raw == nullptr) {
        return {};
    }
    std::filesystem::path out(raw);
    std::free(raw);
    return out;
}
#endif

} // namespace

int main(int argc, char** argv)
{
    // Only the isolated test runner may trigger these synthetic faults.
    const auto root = std::filesystem::current_path();
    if (argc != 2 || !root.filename().u8string().starts_with(u8"baas-crash-probe-") ||
        has_ipc_token_env()) {
        return 2;
    }
#ifdef _WIN32
    const auto local = local_app_data_dir();
    if (local.empty() || !std::filesystem::equivalent(root, local)) {
        return 2;
    }
#endif
    const std::string mode(argv[1]);
    baas::BAASCrashReportConfig crash_cfg;
    crash_cfg.flush_log_tail_after_dump = baas::BAASLogSystem::is_initialized();
    baas::BAASCrashReport crash_report;
    if (!crash_report.install(crash_cfg)) {
        return 3;
    }

    if (mode == "idle") {
#ifdef _WIN32
        std::array<wchar_t, MAX_PATH> system{};
        std::array<wchar_t, MAX_PATH> loaded{};
        const auto library = GetModuleHandleW(L"dbghelp.dll");
        if (!library || !GetSystemDirectoryW(system.data(), MAX_PATH) ||
            !GetModuleFileNameW(library, loaded.data(), MAX_PATH) ||
            !std::filesystem::equivalent(
                    loaded.data(),
                    std::filesystem::path(system.data()) / L"dbghelp.dll"
            )) {
            return 3;
        }
#endif
        return 0;
    }
#ifdef _WIN32
    if (mode == "exception") {
        RaiseException(0xe0424141, EXCEPTION_NONCONTINUABLE, 0, nullptr);
    }
#else
    if (mode == "abort") {
        std::raise(SIGABRT);
    }
    if (mode == "segv") {
        std::raise(SIGSEGV);
    }
#endif
    return 2;
}
