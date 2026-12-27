#ifndef BAAS_CPP_HOST_BAASAPPHOST_H_
#define BAAS_CPP_HOST_BAASAPPHOST_H_

#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "RuntimePaths.h"
#include "config/BAASOcrRuntimeSettings.h"
#include "core_defines.h"
#include "host/BAASBattleControlToken.h"
#include "host/BAASControlChannel.h"
#include "host/BAASCrashReport.h"
#include "host/BAASProcessControl.h"
#include "host/BAASRuntimeInstanceLock.h"
#include "log/BAASLogTypes.h"
#include "utils/BAASSystemUtil.h"

BAAS_NAMESPACE_BEGIN

struct BAASAppHostConfig {
    std::string role = "app";
    std::filesystem::path project_dir;
    bool init_winsock = true;

    bool enable_logging = false;
    BAASLogConfig log_config;

    bool enable_crash_report = false;
    BAASCrashReportConfig crash_report_config;

    bool enable_process_control = false;
    BAASProcessControlConfig process_control_config;

    bool enable_control_channel = false;
    BAASControlChannelConfig control_channel_config;

    bool enable_instance_lock = false;
    std::filesystem::path instance_lock_file;
    BAASRuntimeLockOptions instance_lock_options;

    bool load_ocr_runtime_settings = false;
};

// RAII process host shell owning winsock, paths, logging, crash reporting,
// runtime instance lock, OCR runtime settings, process control, control channel,
// and extensible LIFO shutdown hooks with deterministic reverse teardown.
class BAASAppHost {
public:
    BAASAppHost();
    explicit BAASAppHost(BAASAppHostConfig config);
    ~BAASAppHost() noexcept;

    BAASAppHost(const BAASAppHost&) = delete;
    BAASAppHost& operator=(const BAASAppHost&) = delete;

    void start(BAASAppHostConfig config);

    // Deterministic reverse teardown:
    // 1. Stop BAASControlChannel & BAASProcessControl
    // 2. Run registered shutdown hooks in LIFO order
    // 3. Release BAASRuntimeInstanceLock
    // 4. Uninstall BAASCrashReport
    // 5. Flush & shutdown BAASLogSystem (if owned by this host)
    // 6. Release BAASWinsockGuard
    void shutdown() noexcept;

    void register_shutdown_hook(
            std::string name,
            std::function<void()> hook
    );

    [[nodiscard]] bool is_running() const noexcept
    {
        return running_;
    }

    [[nodiscard]] const std::string& role() const noexcept
    {
        return role_;
    }

    [[nodiscard]] const RuntimePaths& paths() const noexcept
    {
        return paths_;
    }

    [[nodiscard]] const std::shared_ptr<BAASBattleControlToken>& control_token() const noexcept
    {
        return control_token_;
    }

    [[nodiscard]] BAASCrashReport& crash_report() noexcept
    {
        return crash_report_;
    }

    [[nodiscard]] BAASProcessControl& process_control() noexcept
    {
        return process_control_;
    }

    [[nodiscard]] const std::shared_ptr<BAASControlChannel>& control_channel() const noexcept
    {
        return control_channel_;
    }

    [[nodiscard]] bool has_instance_lock() const noexcept
    {
        return instance_lock_ != nullptr && instance_lock_->is_locked();
    }

    [[nodiscard]] BAASRuntimeInstanceLock& instance_lock();

    [[nodiscard]] const std::optional<BAASOcrRuntimeSettings>& ocr_runtime_settings() const noexcept
    {
        return ocr_settings_;
    }

private:
    struct ShutdownHook {
        std::string name;
        std::function<void()> fn;
    };

    std::string role_ = "app";
    bool running_ = false;
    bool owns_log_system_ = false;

    std::optional<BAASWinsockGuard> winsock_guard_;
    RuntimePaths paths_;
    BAASCrashReport crash_report_;
    std::unique_ptr<BAASRuntimeInstanceLock> instance_lock_;
    std::optional<BAASOcrRuntimeSettings> ocr_settings_;
    std::shared_ptr<BAASBattleControlToken> control_token_;
    BAASProcessControl process_control_;
    std::shared_ptr<BAASControlChannel> control_channel_;

    std::mutex hooks_mutex_;
    std::vector<ShutdownHook> shutdown_hooks_;
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_HOST_BAASAPPHOST_H_
