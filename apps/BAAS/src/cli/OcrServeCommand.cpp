#include "cli/OcrServeCommand.h"

#include <condition_variable>
#include <filesystem>
#include <iostream>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>

#include "BAASLocalHttp.h"
#include "RuntimePaths.h"
#include "host/BAASAppHost.h"
#include "host/BAASControlChannel.h"
#include "host/BAASProcessControl.h"
#include "host/BAASRuntimeInstanceLock.h"
#include "log/BAASLogSystem.h"
#include "log/BAASModuleLogger.h"
#include "ocr/BAASOCR.h"
#include "ocr_server/OcrServer.h"
#include "utils/BAASTextUtil.h"

BAAS_NAMESPACE_BEGIN

namespace {

const auto kLog = baas_get_logger("cli.ocr.serve");

BAASLogConfig build_ocr_log_config(
        const BAASLoggingOptions& opts,
        const std::filesystem::path& project_dir,
        const std::string& active_token,
        const std::string& captured_ipc_token
)
{
    BAASLogConfig log_cfg;
    log_cfg.role = "ocr";
    log_cfg.stderr_format =
            (opts.log_format == "json") ? BAASLogFormat::JSONL : BAASLogFormat::TEXT;
    log_cfg.file_format = log_cfg.stderr_format;

    BAASLogLevel level = BAASLogLevel::INFO;
    if (!opts.log_level.empty() && baas_try_parse_log_level(opts.log_level, level)) {
        log_cfg.default_level = level;
        log_cfg.stderr_level = level;
        log_cfg.file_level = level;
    }

    if (opts.log_mode == "null") {
        log_cfg.mode = BAASLogMode::NULL_SINK;
    } else if (opts.log_mode == "file") {
        log_cfg.mode = BAASLogMode::FILE_ONLY;
        log_cfg.log_dir = opts.log_dir.empty()
                ? RuntimePaths::from_project_dir(project_dir).output_dir
                : BAASTextUtil::utf8_to_path(opts.log_dir);
    } else if (opts.log_mode == "stderr_and_file") {
        log_cfg.mode = BAASLogMode::STDERR_AND_FILE;
        log_cfg.log_dir = opts.log_dir.empty()
                ? RuntimePaths::from_project_dir(project_dir).output_dir
                : BAASTextUtil::utf8_to_path(opts.log_dir);
    } else {
        log_cfg.mode = BAASLogMode::STDERR_ONLY;
    }

    if (!active_token.empty()) {
        log_cfg.redact_secrets.push_back(active_token);
    }
    if (!captured_ipc_token.empty() && captured_ipc_token != active_token) {
        log_cfg.redact_secrets.push_back(captured_ipc_token);
    }
    return log_cfg;
}

BAASControlChannelConfig build_control_config(
        const BAASControlHandleOptions& opts,
        const std::string& role
)
{
    BAASControlChannelConfig ch_cfg;
    ch_cfg.role = role;
    ch_cfg.cancel_on_pipe_eof = true;
    if (opts.control_mode == "inherited_handles") {
        ch_cfg.mode = BAASControlTransportMode::INHERITED_HANDLES;
#ifdef _WIN32
        ch_cfg.in_handle = static_cast<std::intptr_t>(opts.control_in_handle);
        ch_cfg.out_handle = static_cast<std::intptr_t>(opts.control_out_handle);
#else
        ch_cfg.in_handle = static_cast<std::intptr_t>(opts.control_in_fd);
        ch_cfg.out_handle = static_cast<std::intptr_t>(opts.control_out_fd);
#endif
    } else if (opts.control_mode == "guarded_stdio") {
        ch_cfg.mode = BAASControlTransportMode::GUARDED_STDIO;
    } else {
        ch_cfg.mode = BAASControlTransportMode::LEGACY_V1_STDIO;
    }
    return ch_cfg;
}

} // namespace

int run_ocr_serve(
        const BAASOcrServeOptions& options,
        const std::string& captured_ipc_token
)
{
    OcrServerConfig config;
    config.project_dir = std::filesystem::canonical(
            RuntimePaths::resolve_project_dir(
                    BAASTextUtil::utf8_to_path(options.project.project_dir)
            )
    );
    config.host = options.host;
    config.port = options.port;
    config.max_queue = options.max_queue;
    config.token = ipc_token_from_environment();

    if (options.no_auth && (!config.token.empty() || options.supervision.parent_pid > 0)) {
        throw std::invalid_argument("Managed OCR requires authentication");
    }
    const bool generated = !options.no_auth && config.token.empty();
    if (generated) {
        config.token = baas_random_ipc_token();
    }

    const std::string id = BAASTextUtil::sha256_hex(
            BAASTextUtil::path_to_utf8(config.project_dir)
    );
    const std::filesystem::path runtime_file = options.runtime_file.empty()
            ? (baas_private_runtime_root() / id / "ocr_serve.runtime.json")
            : BAASTextUtil::utf8_to_path(options.runtime_file);

    BAASAppHostConfig host_cfg;
    host_cfg.role = "ocr";
    host_cfg.project_dir = config.project_dir;
    host_cfg.init_winsock = true;
    host_cfg.enable_logging = true;
    host_cfg.log_config = build_ocr_log_config(
            options.logging,
            config.project_dir,
            config.token,
            captured_ipc_token
    );
    host_cfg.enable_crash_report = true;
    host_cfg.load_ocr_runtime_settings = true;
    host_cfg.enable_instance_lock = true;
    host_cfg.instance_lock_file = runtime_file;
    host_cfg.instance_lock_options = BAASRuntimeLockOptions{
        .expected_role = "ocr_serve",
        .expected_event = "ready"
    };
    host_cfg.enable_process_control = true;
    host_cfg.process_control_config.parent_pid = options.supervision.parent_pid;
    host_cfg.enable_control_channel = true;
    host_cfg.control_channel_config = build_control_config(options.control, "ocr");

    BAASAppHost host(std::move(host_cfg));
    host.register_shutdown_hook("baas_ocr_shutdown", []() {
        BAASOCR::shared().shutdown();
    });

    BAASRuntimeInstanceLock project_lock(
            baas_private_runtime_root() / id / "instance",
            BAASRuntimeLockOptions{.expected_role = "ocr_serve", .expected_event = "ready"}
    );

    if (host.ocr_runtime_settings().has_value()) {
        BAASOCR::shared().set_runtime_settings(*host.ocr_runtime_settings());
    }

    config.instance_id = id;
    config.generation = baas_random_ipc_token().substr(0, 24);
    auto server = std::make_shared<OcrServer>(config);
    const int port = server->start();
    const std::string ready_host = config.host == "localhost" ? "127.0.0.1" : config.host;
    BAAS_LOG_INFO(kLog, "ocr_server.ready", "host", ready_host, "port", port);

    auto ready = server->health();
    ready["event"] = "ready";
    ready["role"] = "ocr_serve";
    ready["pid"] = BAASProcessControl::current_pid();
    ready["instance_id"] = id;
    ready["host"] = ready_host;
    ready["port"] = port;
    ready["url"] = std::string("http://") + (config.host == "::1" ? "[::1]" : "127.0.0.1") +
                   ":" + std::to_string(port);
    ready["auth_required"] = !options.no_auth;

    auto record = ready;
    if (generated) {
        record["auth_token"] = config.token;
    }
    host.instance_lock().publish_json(record);
    ready["runtime_file"] = BAASTextUtil::path_to_utf8(runtime_file);

    const auto& channel = host.control_channel();
    if (channel && channel->transport_mode() != BAASControlTransportMode::LEGACY_V1_STDIO) {
        std::weak_ptr<OcrServer> weak_server = server;
        channel->register_method("ocr.status", [weak_server](const nlohmann::json&) {
            if (auto locked = weak_server.lock()) {
                return BAASControlRpcResult::success(locked->health());
            }
            return BAASControlRpcResult::failure(-32000, "OCR server is shutting down");
        });
        (void)channel->send_notification("ocr.ready", ready, BAASControlPriority::P1_EVENT);
    } else {
        std::cout << ready.dump() << std::endl;
    }

    struct CancelWaiter {
        std::mutex mutex;
        std::condition_variable cv;
        bool cancelled = false;
    };
    auto waiter = std::make_shared<CancelWaiter>();
    host.control_token()->on_cancel([waiter]() {
        std::lock_guard<std::mutex> lock(waiter->mutex);
        waiter->cancelled = true;
        waiter->cv.notify_all();
    });
    {
        std::unique_lock<std::mutex> lock(waiter->mutex);
        waiter->cv.wait(lock, [&]() { return waiter->cancelled; });
    }

    if (channel) {
        channel->stop(true);
    }
    const bool healthy = server->running();
    server->stop();
    server.reset();
    BAAS_LOG_INFO(kLog, "ocr_server.stopped");
    project_lock.release();
    host.shutdown();
    return healthy ? 0 : 1;
}

BAAS_NAMESPACE_END
