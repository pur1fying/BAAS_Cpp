#include "host/BAASAppHost.h"

#include <utility>

#include "BAASExceptions.h"
#include "log/BAASLogSystem.h"
#include "log/BAASModuleLogger.h"

BAAS_NAMESPACE_BEGIN

namespace {

const auto kHostLog = baas_get_logger("host.app_host");

} // namespace

BAASAppHost::BAASAppHost()
    : control_token_(std::make_shared<BAASBattleControlToken>())
{
}

BAASAppHost::BAASAppHost(BAASAppHostConfig config)
{
    start(std::move(config));
}

BAASAppHost::~BAASAppHost() noexcept
{
    shutdown();
}

void BAASAppHost::start(BAASAppHostConfig config)
{
    if (running_) {
        shutdown();
    }

    role_ = config.role.empty() ? std::string("app") : config.role;
    ocr_settings_.reset();
    control_channel_.reset();
    control_token_ = std::make_shared<BAASBattleControlToken>();

    try {
        // 1. Platform networking guard.
        if (config.init_winsock) {
            winsock_guard_.emplace();
            if (!winsock_guard_->initialized()) {
                throw RuntimeError("Failed to initialize Winsock");
            }
        }

        // 2. Runtime directory resolution via auto-detection sentinel (never writes to disk).
        paths_ = RuntimePaths::from_project_dir(
                RuntimePaths::resolve_project_dir(config.project_dir)
        );

        // 3. Structured logging system.
        if (config.enable_logging) {
            BAASLogConfig log_cfg = config.log_config;
            if (log_cfg.role.empty() || (role_ != "app" && log_cfg.role == "app")) {
                log_cfg.role = role_;
            }
            BAASLogSystem::init(log_cfg);
            owns_log_system_ = true;
        }

        // 4. Explicit RAII crash reporting (no static destructor).
        if (config.enable_crash_report && !crash_report_.install(config.crash_report_config)) {
            BAAS_LOG_WARN(kHostLog, "app_host.crash_report_install_failed", "role", role_);
        }

        // 5. Pure read-only OCR runtime settings (consistent fallback with OcrCommand/BAASOCR).
        if (config.load_ocr_runtime_settings) {
            ocr_settings_ = BAASOcrRuntimeSettings::load_or_default(paths_);
        }

        // 6. Cross-process exclusive runtime instance lock.
        if (config.enable_instance_lock) {
            if (config.instance_lock_file.empty()) {
                throw ValueError("BAASAppHostConfig::instance_lock_file is empty");
            }
            BAASRuntimeLockOptions lock_opts = config.instance_lock_options;
            if (lock_opts.expected_role.empty()) {
                lock_opts.expected_role = role_;
            }
            instance_lock_ = std::make_unique<BAASRuntimeInstanceLock>(
                    config.instance_lock_file,
                    std::move(lock_opts)
            );
        }

        // 7. Parent watchdog and OS signal bridge.
        if (config.enable_process_control) {
            BAASProcessControlConfig pc_cfg = config.process_control_config;
            if (!pc_cfg.control_token) {
                pc_cfg.control_token = control_token_;
            }
            process_control_.start(pc_cfg);
        }

        // 8. Symmetric JSON-RPC control & event plane.
        if (config.enable_control_channel) {
            BAASControlChannelConfig ch_cfg = std::move(config.control_channel_config);
            if (ch_cfg.role.empty()) {
                ch_cfg.role = role_;
            }
            if (!ch_cfg.control_token) {
                ch_cfg.control_token = control_token_;
            }
            control_channel_ = std::make_shared<BAASControlChannel>();
            control_channel_->start(std::move(ch_cfg));
        }

        running_ = true;
        BAAS_LOG_DEBUG(kHostLog, "app_host.started", "role", role_);
    } catch (...) {
        shutdown();
        throw;
    }
}

void BAASAppHost::register_shutdown_hook(
        std::string name,
        std::function<void()> hook
)
{
    if (!hook) {
        return;
    }
    std::lock_guard<std::mutex> lock(hooks_mutex_);
    shutdown_hooks_.push_back(ShutdownHook{std::move(name), std::move(hook)});
}

BAASRuntimeInstanceLock& BAASAppHost::instance_lock()
{
    if (!instance_lock_) {
        throw RuntimeError("BAASAppHost instance lock is not enabled");
    }
    return *instance_lock_;
}

void BAASAppHost::shutdown() noexcept
{
    // 1. Stop control plane and process watchdog first (business stop).
    if (control_channel_) {
        control_channel_->stop(true);
    }
    process_control_.stop();

    // 2. Execute registered shutdown hooks in strict LIFO order (including re-entrantly added hooks).
    for (;;) {
        std::vector<ShutdownHook> hooks;
        {
            std::lock_guard<std::mutex> lock(hooks_mutex_);
            if (shutdown_hooks_.empty()) {
                break;
            }
            hooks.swap(shutdown_hooks_);
        }
        for (auto it = hooks.rbegin(); it != hooks.rend(); ++it) {
            if (!it->fn) {
                continue;
            }
            try {
                it->fn();
            } catch (const std::exception& err) {
                BAAS_LOG_ERROR(
                        kHostLog,
                        "app_host.shutdown_hook_failed",
                        "hook", it->name,
                        "error", err.what()
                );
            } catch (...) {
                BAAS_LOG_ERROR(
                        kHostLog,
                        "app_host.shutdown_hook_failed",
                        "hook", it->name,
                        "error", "unknown"
                );
            }
        }
    }

    // 3. Release exclusive runtime instance lock and clear post-shutdown optional state.
    control_channel_.reset();
    ocr_settings_.reset();
    instance_lock_.reset();

    // 4. Uninstall crash report before tearing down logging and before process loader lock.
    crash_report_.uninstall();

    // 5. Flush and shut down structured logging if owned by this host.
    if (owns_log_system_) {
        BAASLogSystem::flush();
        BAASLogSystem::shutdown();
        owns_log_system_ = false;
    }

    // 6. Release Winsock guard last.
    winsock_guard_.reset();
    running_ = false;
}

BAAS_NAMESPACE_END
