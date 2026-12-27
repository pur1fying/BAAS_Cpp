#include "cli/OcrServeCommand.h"

#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <string>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#else
#include <unistd.h>
#endif

#include "RuntimePaths.h"
#include "cli/ProcessControl.h"
#include "cli/RuntimeInstanceLock.h"
#include "log/BAASLogSystem.h"
#include "log/BAASModuleLogger.h"
#include "module/auto_fight/workflow/AuthoringHash.h"
#include "ocr_server/OcrServer.h"

BAAS_NAMESPACE_BEGIN

namespace {

const auto kLog = baas_get_logger("cli.ocr.serve");

} // namespace

int run_ocr_serve(const CliRequest& request)
{
    OcrServerConfig config;
    config.project_dir = std::filesystem::canonical(
            RuntimePaths::resolve_project_dir(utf8_to_path(request.value("--project-dir"))));
    config.host = request.value("--host", "127.0.0.1");
    config.port = request.number("--port", 0, 0, 65535);
    config.max_queue = request.number("--max-queue", 32, 2, 64);
    config.token = ipc_token_from_environment();
    const int parent = request.number("--parent-pid", 0, 1, 2147483647);
    ProcessControl control(parent);
    const bool no_auth = request.options.contains("--no-auth");
    if (no_auth && (!config.token.empty() || parent)) {
        throw std::invalid_argument("Managed OCR requires authentication");
    }
    const bool generated = !no_auth && config.token.empty();
    if (generated) {
        config.token = random_ipc_token();
    }
    const auto mode = request.value("--log-mode", "stderr");
    const auto format = request.value("--log-format", "text");
    if ((mode != "stderr" && mode != "file" && mode != "null") || (format != "text" && format != "json")) {
        throw std::invalid_argument("Invalid logging option");
    }
    BAASLogConfig log_cfg;
    log_cfg.role = "ocr";
    log_cfg.stderr_format = (format == "json") ? BAASLogFormat::JSONL : BAASLogFormat::TEXT;
    log_cfg.file_format = log_cfg.stderr_format;
    if (mode == "null") {
        log_cfg.mode = BAASLogMode::NULL_SINK;
    } else if (mode == "file") {
        log_cfg.mode = BAASLogMode::FILE_ONLY;
        log_cfg.log_dir = RuntimePaths::from_project_dir(config.project_dir).output_dir;
    } else {
        log_cfg.mode = BAASLogMode::STDERR_ONLY;
    }
    if (!config.token.empty()) {
        log_cfg.redact_secrets.push_back(config.token);
    }
    BAASLogSystem::init(log_cfg);

    const auto id = sha256_hex(path_to_utf8(config.project_dir));
    const auto file = request.options.contains("--runtime-file")
            ? utf8_to_path(request.value("--runtime-file"))
            : private_runtime_root() / id / "ocr_serve.runtime.json";
    RuntimeInstanceLock project_lock(private_runtime_root() / id / "instance");
    RuntimeInstanceLock instance(file);
    config.instance_id = id;
    config.generation = random_ipc_token().substr(0, 24);
    OcrServer server(config);
    const int port = server.start();
    const std::string ready_host = config.host == "localhost" ? "127.0.0.1" : config.host;
    BAAS_LOG_INFO(kLog, "ocr_server.ready", "host", ready_host, "port", port);
#ifdef _WIN32
    const auto pid = GetCurrentProcessId();
#else
    const auto pid = getpid();
#endif
    auto ready = server.health();
    ready["event"] = "ready";
    ready["role"] = "ocr_serve";
    ready["pid"] = pid;
    ready["instance_id"] = id;
    ready["host"] = ready_host;
    ready["port"] = port;
    ready["url"] = std::string("http://") + (config.host == "::1" ? "[::1]" : "127.0.0.1")
            + ":" + std::to_string(port);
    ready["auth_required"] = !no_auth;
    auto record = ready;
    if (generated) {
        record["auth_token"] = config.token;
    }
    instance.publish(record.dump());
    ready["runtime_file"] = path_to_utf8(file);
    std::cout << ready.dump() << std::endl;
    control.wait();
    const bool healthy = server.running();
    server.stop();
    BAAS_LOG_INFO(kLog, "ocr_server.stopped");
    BAASLogSystem::flush();
    return healthy ? 0 : 1;
}

BAAS_NAMESPACE_END
