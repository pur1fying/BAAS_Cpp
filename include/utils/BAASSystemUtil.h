#ifndef BAAS_CPP_UTILS_BAASSYSTEMUTIL_H_
#define BAAS_CPP_UTILS_BAASSYSTEMUTIL_H_

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include "core_defines.h"

BAAS_NAMESPACE_BEGIN

struct BAASProcessOptions {
    std::filesystem::path working_directory;
    std::uint32_t timeout_ms = 0; // 0 means wait indefinitely.
    bool capture_stdout = true;
    bool capture_stderr = true;
    bool inherit_handles = false;
    std::size_t max_output_bytes = 4U * 1024U * 1024U;
};

struct BAASProcessResult {
    bool launched = false;
    bool timed_out = false;
    int exit_code = -1;
    std::string stdout_text;
    std::string stderr_text;
    std::string error_message;

    [[nodiscard]] bool ok() const noexcept
    {
        return launched && !timed_out && exit_code == 0;
    }
};

// Idempotent RAII Winsock guard (safe to nest across scopes/threads; no-op on non-Windows).
class BAASWinsockGuard {
public:
    BAASWinsockGuard() noexcept;
    ~BAASWinsockGuard() noexcept;

    BAASWinsockGuard(const BAASWinsockGuard&) = delete;
    BAASWinsockGuard& operator=(const BAASWinsockGuard&) = delete;
    BAASWinsockGuard(BAASWinsockGuard&& other) noexcept;
    BAASWinsockGuard& operator=(BAASWinsockGuard&& other) noexcept;

    [[nodiscard]] bool initialized() const noexcept
    {
        return active_;
    }

private:
    bool active_ = false;
};

class BAASSystemUtil {
public:
    // Idempotent process-wide Winsock initialization.
    static bool initWinsock();

    // Execute an executable directly with an argument array (no shell / zero shell injection).
    [[nodiscard]] static BAASProcessResult run_process(
            const std::filesystem::path& executable,
            const std::vector<std::string>& args = {},
            const BAASProcessOptions& options = {}
    );

    // Quote one Windows argument according to CommandLineToArgvW rules.
    [[nodiscard]] static std::wstring quote_windows_arg(std::wstring_view arg);

    // Legacy string-command wrappers retained for Stage 1A compatibility (routed via run_process).
    static void executeCommandWithoutOutPut(const std::string& command);

    static std::string executeCommandAndGetOutput(const std::string& command);
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_UTILS_BAASSYSTEMUTIL_H_
