#ifndef BAAS_CPP_HOST_BAASCRASHREPORT_H_
#define BAAS_CPP_HOST_BAASCRASHREPORT_H_

#include <cstddef>
#include <filesystem>
#include <memory>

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
// Windows SEH writes the filtered .dmp FIRST, then strictly afterwards flushes the BAASLogSystem
// ringbuffer black-box tail to <dump_base>.tail.jsonl via try_lock.
// POSIX signal handler remains 100% async-signal-safe.
class BAASCrashReport {
public:
    BAASCrashReport();
    explicit BAASCrashReport(const BAASCrashReportConfig& config);
    ~BAASCrashReport() noexcept;

    BAASCrashReport(const BAASCrashReport&) = delete;
    BAASCrashReport& operator=(const BAASCrashReport&) = delete;
    BAASCrashReport(BAASCrashReport&& other) noexcept;
    BAASCrashReport& operator=(BAASCrashReport&& other) noexcept;

    bool install(const BAASCrashReportConfig& config) noexcept;

    void uninstall() noexcept;

    [[nodiscard]] bool is_installed() const noexcept;

    [[nodiscard]] std::filesystem::path dump_path() const;

    [[nodiscard]] std::filesystem::path tail_log_path() const;

    // Prunes oldest .dmp files (and paired .tail.jsonl files) exceeding max_files.
    static std::size_t prune_old_dumps(
            const std::filesystem::path& dump_dir,
            std::size_t max_files
    ) noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_HOST_BAASCRASHREPORT_H_
