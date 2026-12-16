#include <cstdlib>
#include <filesystem>
#include <string>

#ifdef _WIN32
#include <array>

#include <windows.h>
#else
#include <csignal>
#endif

#include "cli/CrashReport.h"

int main(int argc, char** argv)
{
    // Only the isolated test runner may trigger these synthetic faults.
    const auto root = std::filesystem::current_path();
    if (argc != 2 || !root.filename().u8string().starts_with(u8"baas-crash-probe-") ||
        std::getenv("BAAS_IPC_TOKEN")) {
        return 2;
    }
#ifdef _WIN32
    const auto local = _wgetenv(L"LOCALAPPDATA");
    if (!local || !std::filesystem::equivalent(root, local)) {
        return 2;
    }
#endif
    const std::string mode(argv[1]);
    baas::install_crash_report();
    if (mode == "idle") {
#ifdef _WIN32
        std::array<wchar_t, MAX_PATH> system{};
        std::array<wchar_t, MAX_PATH> loaded{};
        const auto library = GetModuleHandleW(L"dbghelp.dll");
        if (!library || !GetSystemDirectoryW(system.data(), MAX_PATH) ||
            !GetModuleFileNameW(library, loaded.data(), MAX_PATH) ||
            !std::filesystem::equivalent(loaded.data(), std::filesystem::path(system.data()) / L"dbghelp.dll")) {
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
