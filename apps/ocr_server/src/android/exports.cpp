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

void ensure_android_logging()
{
    if (baas::BAASLogSystem::is_initialized()) {
        return;
    }
    baas::BAASLogConfig log_cfg;
    // STDERR_ONLY maps to android_sink_mt("BAAS") on Android with zero ./output/ creation.
    log_cfg.mode = baas::BAASLogMode::STDERR_ONLY;
    log_cfg.stderr_format = baas::BAASLogFormat::TEXT;
    log_cfg.role = "ocr_android";
    log_cfg.ringbuffer_capacity = 0;
    log_cfg.sweep_on_init = false;
    baas::BAASLogSystem::init(log_cfg);
}

} // namespace

extern "C" void start_server(const char* res_dir)
{
    try {
        std::lock_guard lock(lifecycle);
        if (res_dir == nullptr || server) {
            return;
        }
        ensure_android_logging();
        baas::OcrServerConfig config;
        config.project_dir = baas::utf8_to_path(res_dir);
        const auto settings = baas::BAASOcrRuntimeSettings::load_from_paths(
                baas::RuntimePaths::from_project_dir(config.project_dir)
        );
        if (!settings.loaded_from_file) {
            return;
        }
        baas::BAASOCR::shared().set_runtime_settings(settings);
        config.host = settings.server.host;
        config.port = settings.server.port;
        if (config.port <= 0 || config.port > 65535) {
            return;
        }
        auto candidate = std::make_unique<baas::OcrServer>(std::move(config));
        const int bound_port = candidate->start();
        BAAS_LOG_INFO(kLog, "android_ocr.started", "port", bound_port);
        server = std::move(candidate);
    } catch (const std::exception& e) {
        BAAS_LOG_ERROR(kLog, "android_ocr.start_failed", "error", e.what());
        // The legacy void ABI reports startup failure through the readiness probe.
    } catch (...) {
        // The legacy void ABI reports startup failure through the readiness probe.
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
