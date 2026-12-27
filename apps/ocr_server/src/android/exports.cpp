#include "android/exports.h"

#include <exception>
#include <filesystem>
#include <memory>
#include <mutex>
#include <utility>

#include "RuntimePaths.h"
#include "config/BAASOcrRuntimeSettings.h"
#include "log/BAASLogSystem.h"
#include "log/BAASModuleLogger.h"
#include "ocr/BAASOCR.h"
#include "ocr_server/OcrServer.h"

namespace {

const auto kLog = baas::baas_get_logger("ocr.android");

std::mutex lifecycle;
std::unique_ptr<baas::OcrServer> server;

bool ensure_android_logging()
{
    if (baas::BAASLogSystem::is_initialized()) {
        return false;
    }
    baas::BAASLogConfig log_cfg;
    // STDERR_ONLY maps to chunked __android_log_write("BAAS") on Android with zero ./output/ creation.
    log_cfg.mode = baas::BAASLogMode::STDERR_ONLY;
    log_cfg.stderr_format = baas::BAASLogFormat::TEXT;
    log_cfg.role = "ocr_android";
    log_cfg.ringbuffer_capacity = 0;
    log_cfg.sweep_on_init = false;
    baas::BAASLogSystem::init(log_cfg);
    return true;
}

void shutdown_if_started_here(bool initialized_logging) noexcept
{
    if (initialized_logging) {
        baas::BAASLogSystem::flush();
        baas::BAASLogSystem::shutdown();
    }
}

} // namespace

extern "C" void start_server(const char* res_dir)
{
    try {
        std::lock_guard lock(lifecycle);
        if (res_dir == nullptr || server) {
            return;
        }
        bool initialized_logging = false;
        try {
            initialized_logging = ensure_android_logging();
            baas::OcrServerConfig config;
            config.project_dir = baas::utf8_to_path(res_dir);
            const auto settings = baas::BAASOcrRuntimeSettings::load_from_paths(
                    baas::RuntimePaths::from_project_dir(config.project_dir)
            );
            if (!settings.loaded_from_file) {
                BAAS_LOG_ERROR(kLog, "android_ocr.config_missing", "project_dir", config.project_dir);
                shutdown_if_started_here(initialized_logging);
                return;
            }
            baas::BAASOCR::shared().set_runtime_settings(settings);
            config.host = settings.server.host;
            config.port = settings.server.port;
            if (config.port <= 0 || config.port > 65535) {
                BAAS_LOG_ERROR(kLog, "android_ocr.invalid_port", "port", config.port);
                shutdown_if_started_here(initialized_logging);
                return;
            }
            auto candidate = std::make_unique<baas::OcrServer>(std::move(config));
            const int bound_port = candidate->start();
            BAAS_LOG_INFO(kLog, "android_ocr.started", "port", bound_port);
            server = std::move(candidate);
        } catch (const std::exception& e) {
            BAAS_LOG_ERROR(kLog, "android_ocr.start_failed", "error", e.what());
            shutdown_if_started_here(initialized_logging);
            // The legacy void ABI reports startup failure through the readiness probe.
        } catch (...) {
            BAAS_LOG_ERROR(kLog, "android_ocr.start_failed", "error", "unknown_exception");
            shutdown_if_started_here(initialized_logging);
            // The legacy void ABI reports startup failure through the readiness probe.
        }
    } catch (...) {
        // Do not propagate exceptions across the legacy C ABI.
    }
}

extern "C" void stop_server()
{
    try {
        std::lock_guard lock(lifecycle);
        server.reset();
        BAAS_LOG_INFO(kLog, "android_ocr.stopped");
        baas::BAASLogSystem::shutdown();
    } catch (...) {
        // Do not propagate exceptions across the legacy C ABI.
    }
}
