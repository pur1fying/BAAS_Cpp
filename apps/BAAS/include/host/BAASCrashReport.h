#ifndef BAAS_CPP_HOST_BAASCRASHREPORT_H_
#define BAAS_CPP_HOST_BAASCRASHREPORT_H_

#include <cstddef>
#include <cstdint>
#include <filesystem>

#include "core_defines.h"

BAAS_NAMESPACE_BEGIN

struct BAASCrashReportConfig {
    // Empty defaults to baas_private_runtime_root() / "crash".
    std::filesystem::path dump_dir;
    std::size_t max_dump_files = 20;
    bool flush_log_tail_after_dump = true;
    bool install_terminate_handler = true;
};

// Explicitly RAII-managed crash reporter (zero static destructor uninstall / loader-lock risk).
// Windows SEH avoids C++/CRT heap allocations in BAASCrashReport itself and writes the filtered
// .dmp FIRST, then flushes the BAASLogSystem ringbuffer tail to an owner-only <dump_base>.tail.jsonl
// (note: Win32 CreateFileW / in-process MiniDumpWriteDump may still acquire the process heap lock).
// POSIX signal handler remains 100% async-signal-safe.
class BAASCrashReport {
public:
    BAASCrashReport() = default;
    explicit BAASCrashReport(const BAASCrashReportConfig& config);
    ~BAASCrashReport() noexcept;

    BAASCrashReport(const BAASCrashReport&) = delete;
    BAASCrashReport& operator=(const BAASCrashReport&) = delete;
    BAASCrashReport(BAASCrashReport&&) = delete;
    BAASCrashReport& operator=(BAASCrashReport&&) = delete;

    bool install(const BAASCrashReportConfig& config) noexcept;

    void uninstall() noexcept;

    [[nodiscard]] bool is_installed() const noexcept
    {
        return owner_id_ != 0;
    }

    // Prunes oldest .dmp files (and paired .tail.jsonl files) exceeding max_files.
    static std::size_t prune_old_dumps(
            const std::filesystem::path& dump_dir,
            std::size_t max_files
    ) noexcept;

private:
    std::uint64_t owner_id_ = 0;
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_HOST_BAASCRASHREPORT_H_
