#include "android/exports.h"

#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <utility>

#include <nlohmann/json.hpp>

#include "RuntimePaths.h"
#include "ocr_server/OcrServer.h"

namespace {

std::mutex lifecycle;
std::unique_ptr<baas::OcrServer> server;

} // namespace

extern "C" void start_server(const char* res_dir)
{
    try {
        std::lock_guard lock(lifecycle);
        if (res_dir == nullptr || server) {
            return;
        }
        baas::OcrServerConfig config;
        config.project_dir = baas::utf8_to_path(res_dir);
        std::ifstream input(config.project_dir / "config/global_setting.json");
        if (!input) {
            input.open(config.project_dir / "resource/global_setting.json");
        }
        const auto settings = nlohmann::json::parse(input);
        const auto& endpoint = settings.at("ocr").at("server");
        config.host = endpoint.value("host", "127.0.0.1");
        config.port = endpoint.value("port", 1145);
        if (config.port <= 0 || config.port > 65535) {
            return;
        }
        auto candidate = std::make_unique<baas::OcrServer>(std::move(config));
        candidate->start();
        server = std::move(candidate);
    } catch (...) {
        // The legacy void ABI reports startup failure through the readiness probe.
    }
}

extern "C" void stop_server()
{
    try {
        std::lock_guard lock(lifecycle);
        server.reset();
    } catch (...) {
        // Do not propagate exceptions across the legacy C ABI.
    }
}
