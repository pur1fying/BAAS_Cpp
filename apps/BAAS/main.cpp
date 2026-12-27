#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#include <nlohmann/json.hpp>
#include <onnxruntime/onnxruntime_c_api.h>

#include "BAAS.h"
#include "BAASExceptions.h"
#include "BAASLocalHttp.h"
#include "RuntimePaths.h"
#include "cli/BAASCheckCommand.h"
#include "cli/BAASCliCore.h"
#include "cli/BAASCliHelpFormatter.h"
#include "cli/BAASFightCommand.h"
#include "cli/BAASInfoCommand.h"
#include "cli/BAASMcpCommand.h"
#include "cli/BAASOcrCommand.h"
#include "cli/BAASVersionCommand.h"
#include "cli/OcrCommand.h"
#include "cli/OcrConnection.h"
#include "cli/OcrServeCommand.h"
#include "host/BAASAppHost.h"
#include "host/BAASControlChannel.h"
#include "log/BAASLogSystem.h"
#include "log/BAASModuleLogger.h"
#include "module/auto_fight/RuntimeEventSink.h"
#include "module/auto_fight/auto_fight.h"
#include "module/auto_fight/mcp/McpServer.h"
#include "module/auto_fight/workflow/WorkflowCheckCli.h"
#include "module/auto_fight/workflow/WorkflowResources.h"
#include "ocr/BAASOCR.h"
#include "utils.h"
#include "utils/BAASRandomUtil.h"
#include "utils/BAASTextUtil.h"

#ifndef BAAS_GIT_COMMIT
#define BAAS_GIT_COMMIT "unknown"
#endif

namespace {

const auto kLog = baas::baas_get_logger("cli.main");

std::string read_env_ipc_token()
{
#ifdef _WIN32
    char* raw = nullptr;
    std::size_t len = 0;
    if (_dupenv_s(&raw, &len, "BAAS_IPC_TOKEN") != 0 || raw == nullptr) {
        return {};
    }
    std::string out(raw);
    std::free(raw);
    return out;
#else
    const char* raw = std::getenv("BAAS_IPC_TOKEN");
    return raw != nullptr ? std::string(raw) : std::string{};
#endif
}

std::string default_run_id()
{
    const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()
    ).count();
    return "run-" + std::to_string(now_ms) + "-" +
           std::to_string(baas::BAASRandomUtil::genRandInt(1000, 999999));
}

bool looks_like_json_file_path(const std::string& spec)
{
    const std::filesystem::path candidate = baas::BAASTextUtil::utf8_to_path(spec);
    if (std::filesystem::is_regular_file(candidate)) {
        return true;
    }
    return candidate.extension() == ".json" || candidate.has_parent_path();
}

baas::BAASLogConfig build_fight_log_config(
        const baas::BAASFightOptions& opts,
        const std::filesystem::path& resolved_project_dir,
        const std::string& captured_ipc_token
)
{
    baas::BAASLogConfig log_cfg;
    log_cfg.role = "fight";
    log_cfg.run_id = opts.run_id;
    log_cfg.stderr_format = (opts.logging.log_format == "json")
            ? baas::BAASLogFormat::JSONL
            : baas::BAASLogFormat::TEXT;
    log_cfg.file_format = log_cfg.stderr_format;

    baas::BAASLogLevel level = baas::BAASLogLevel::INFO;
    if (!opts.logging.log_level.empty() && baas::baas_try_parse_log_level(opts.logging.log_level, level)) {
        log_cfg.default_level = level;
        log_cfg.stderr_level = level;
        log_cfg.file_level = level;
    }

    const std::filesystem::path default_log_dir =
            baas::RuntimePaths::from_project_dir(resolved_project_dir).output_dir;
    if (opts.logging.log_mode == "null") {
        log_cfg.mode = baas::BAASLogMode::NULL_SINK;
    } else if (opts.logging.log_mode == "file") {
        log_cfg.mode = baas::BAASLogMode::FILE_ONLY;
        log_cfg.log_dir = opts.logging.log_dir.empty()
                ? default_log_dir
                : baas::BAASTextUtil::utf8_to_path(opts.logging.log_dir);
    } else if (opts.logging.log_mode == "stderr_and_file") {
        log_cfg.mode = baas::BAASLogMode::STDERR_AND_FILE;
        log_cfg.log_dir = opts.logging.log_dir.empty()
                ? default_log_dir
                : baas::BAASTextUtil::utf8_to_path(opts.logging.log_dir);
    } else {
        log_cfg.mode = baas::BAASLogMode::STDERR_ONLY;
    }

    if (!captured_ipc_token.empty()) {
        log_cfg.redact_secrets.push_back(captured_ipc_token);
    }
    return log_cfg;
}

baas::BAASControlChannelConfig build_fight_control_config(
        const baas::BAASControlHandleOptions& opts
)
{
    baas::BAASControlChannelConfig ch_cfg;
    ch_cfg.role = "fight";
    ch_cfg.cancel_on_pipe_eof = true;
    if (opts.control_mode == "inherited_handles") {
        ch_cfg.mode = baas::BAASControlTransportMode::INHERITED_HANDLES;
#ifdef _WIN32
        ch_cfg.in_handle = static_cast<std::intptr_t>(opts.control_in_handle);
        ch_cfg.out_handle = static_cast<std::intptr_t>(opts.control_out_handle);
#else
        ch_cfg.in_handle = static_cast<std::intptr_t>(opts.control_in_fd);
        ch_cfg.out_handle = static_cast<std::intptr_t>(opts.control_out_fd);
#endif
    } else if (opts.control_mode == "guarded_stdio") {
        ch_cfg.mode = baas::BAASControlTransportMode::GUARDED_STDIO;
    } else {
        ch_cfg.mode = baas::BAASControlTransportMode::LEGACY_V1_STDIO;
    }
    return ch_cfg;
}

int run_fight_command(
        const baas::BAASFightOptions& opts,
        const std::string& captured_ipc_token
)
{
    const std::filesystem::path resolved_project_dir = baas::RuntimePaths::resolve_project_dir(
            baas::BAASTextUtil::utf8_to_path(opts.project.project_dir)
    );

    baas::BAASAppHostConfig host_cfg;
    host_cfg.role = "fight";
    host_cfg.project_dir = resolved_project_dir;
    host_cfg.init_winsock = true;
    host_cfg.enable_logging = true;
    host_cfg.log_config = build_fight_log_config(opts, resolved_project_dir, captured_ipc_token);
    host_cfg.enable_crash_report = true;
    host_cfg.load_ocr_runtime_settings = true;
    host_cfg.enable_process_control = true;
    host_cfg.process_control_config.parent_pid = opts.supervision.parent_pid;
    host_cfg.enable_control_channel = true;
    host_cfg.control_channel_config = build_fight_control_config(opts.control);

    baas::BAASAppHost host(std::move(host_cfg));
    // LIFO teardown: BAASOCR::shutdown() runs first, then reset_globals(), before CrashReport & LogSystem.
    host.register_shutdown_hook("globals_reset", []() {
        baas::reset_globals();
    });
    host.register_shutdown_hook("baas_ocr_shutdown", []() {
        baas::BAASOCR::shared().shutdown();
    });

    try {
        auto remote = baas::connect_ocr(opts.ocr_client.ocr_server, opts.ocr_client.runtime_file);
        const baas::BAASOcrRuntimeSettings* ocr_settings =
                host.ocr_runtime_settings().has_value() ? &(*host.ocr_runtime_settings()) : nullptr;
        baas::init_globals(host.paths().project_dir, !remote, ocr_settings);

        const std::string run_id = opts.run_id.empty() ? default_run_id() : opts.run_id;
        std::shared_ptr<baas::RuntimeEventSink> event_sink;
        const auto& channel = host.control_channel();
        if (channel && channel->transport_mode() != baas::BAASControlTransportMode::LEGACY_V1_STDIO) {
            std::shared_ptr<std::ofstream> mirror_file;
            if (!opts.event_stream.empty() && opts.event_stream != "stdout") {
                const auto stream_path = baas::BAASTextUtil::utf8_to_path(opts.event_stream);
                if (stream_path.has_parent_path()) {
                    std::filesystem::create_directories(stream_path.parent_path());
                }
                mirror_file = std::make_shared<std::ofstream>(
                        stream_path,
                        std::ios::out | std::ios::trunc | std::ios::binary
                );
                if (!mirror_file->is_open()) {
                    throw baas::PathError(
                            "Failed to open event stream output file: " + opts.event_stream
                    );
                }
            }
            event_sink = baas::RuntimeEventSink::to_callback(
                    [channel, mirror_file](const nlohmann::json& event) {
                        (void)channel->send_notification(
                                "event",
                                event,
                                baas::BAASControlPriority::P1_EVENT
                        );
                        if (mirror_file) {
                            (*mirror_file) << event.dump(
                                    -1,
                                    ' ',
                                    false,
                                    nlohmann::json::error_handler_t::replace
                            ) << '\n';
                            mirror_file->flush();
                        }
                    },
                    opts.workflow_id,
                    baas::workflow_resources().identity,
                    run_id
            );
        } else if (!opts.event_stream.empty()) {
            if (opts.event_stream == "stdout") {
                event_sink = baas::RuntimeEventSink::to_stdout(
                        opts.workflow_id,
                        baas::workflow_resources().identity,
                        run_id
                );
            } else {
                event_sink = baas::RuntimeEventSink::to_file(
                        baas::BAASTextUtil::utf8_to_path(opts.event_stream),
                        opts.workflow_id,
                        baas::workflow_resources().identity,
                        run_id
                );
            }
        }

        std::shared_ptr<baas::BAAS> session;
        if (looks_like_json_file_path(opts.run_config)) {
            session = std::make_shared<baas::BAAS>(
                    baas::BAASTextUtil::utf8_to_path(opts.run_config),
                    "headless"
            );
        } else {
            baas::BAAS::check_config(opts.run_config);
            session = std::make_shared<baas::BAAS>(opts.run_config);
        }

        session->set_ocr_backend(std::move(remote));
        std::weak_ptr<baas::BAAS> weak_session = session;
        host.control_token()->on_cancel([weak_session]() {
            if (auto locked = weak_session.lock()) {
                locked->stop();
            }
        });

        {
            baas::AutoFight fight(session.get());
            if (event_sink) {
                fight.set_event_sink(event_sink);
            }
            if (!opts.workflow_file.empty()) {
                fight.init_workflow_file(baas::BAASTextUtil::utf8_to_path(opts.workflow_file));
            } else if (!opts.workflow_name.empty()) {
                fight.init_workflow(baas::BAASTextUtil::utf8_to_path(opts.workflow_name));
            } else {
                fight.init_workflow();
            }

            fight.start_state_transition(opts.skip_enter_fight);
        }

        session.reset();
        event_sink.reset();
        host.shutdown();
        return 0;
    } catch (const baas::MissingAssetError& error) {
        std::cerr << nlohmann::json{
            {"error_code", "MISSING_ASSET"}, {"asset_id", "yolo-models"}, {"message", error.what()}
        }.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) << '\n';
        return 3;
    } catch (const baas::HumanTakeOverError& error) {
        if (host.control_token()->is_cancelled()) {
            return 0;
        }
        if (baas::BAASLogSystem::is_initialized()) {
            BAAS_LOG_ERROR(kLog, "fight.human_takeover", "error", error.what());
            baas::BAASLogSystem::flush();
        } else {
            std::cerr << error.what() << '\n';
        }
        return 1;
    } catch (const std::exception& error) {
        if (baas::BAASLogSystem::is_initialized()) {
            BAAS_LOG_ERROR(kLog, "fight.fatal_error", "error", error.what());
            baas::BAASLogSystem::flush();
        } else {
            std::cerr << error.what() << '\n';
        }
        return 1;
    }
}

} // namespace

int main(int argc, char** argv)
{
#ifdef _WIN32
    SetConsoleOutputCP(CP_UTF8);
    SetConsoleCP(CP_UTF8);
#endif

    std::string captured_ipc_token;
    try {
        captured_ipc_token = read_env_ipc_token();
        baas::consume_ipc_environment();
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }

    const baas::BAASCliParseResult parsed = baas::baas_cli_parse_os(argc, argv, "BAAS_APP");
    if (parsed.is_help()) {
        baas::BAASCliHelpFormatter::write_help(std::cout, parsed.help_text);
        return 0;
    }
    if (!parsed.ok()) {
        if (parsed.command_id == "mcp") {
            return baas::report_mcp_failure(parsed.error_message);
        }
        std::cerr << parsed.error_message << '\n';
        return parsed.exit_code;
    }

    try {
        std::string bind_err;
        if (parsed.command_id == "version") {
            baas::BAASVersionOptions opts;
            if (!baas::baas_bind_version_options(parsed, opts, bind_err)) {
                throw std::invalid_argument(bind_err);
            }
            return baas::baas_run_version_command(opts, std::cout);
        }

        if (parsed.command_id == "info") {
            baas::BAASInfoOptions opts;
            if (!baas::baas_bind_info_options(parsed, opts, bind_err)) {
                throw std::invalid_argument(bind_err);
            }
            baas::BAASInfoRuntimeContext ctx = baas::baas_default_info_context();
            ctx.ort_version = OrtGetApiBase()->GetVersionString();
            ctx.resource_identity = baas::workflow_resources().identity;
            return baas::baas_run_info_command(opts, std::cout, ctx);
        }

        if (parsed.command_id == "check") {
            baas::BAASCheckOptions opts;
            if (!baas::baas_bind_check_options(parsed, opts, bind_err)) {
                throw std::invalid_argument(bind_err);
            }
            const baas::WorkflowCheckRunOptions run_opts{
                .server = std::move(opts.server),
                .language = std::move(opts.language),
                .error_mode = std::move(opts.error_mode),
                .use_stdin = opts.use_stdin,
                .workflow_file = std::move(opts.workflow_file),
            };
            return baas::run_workflow_check(run_opts, BAAS_GIT_COMMIT);
        }

        if (parsed.command_id == "ocr.run") {
            baas::BAASOcrRunOptions opts;
            if (!baas::baas_bind_ocr_run_options(parsed, opts, bind_err)) {
                throw std::invalid_argument(bind_err);
            }
            return baas::run_ocr_run_command(opts);
        }

        if (parsed.command_id == "ocr.test") {
            baas::BAASOcrTestOptions opts;
            if (!baas::baas_bind_ocr_test_options(parsed, opts, bind_err)) {
                throw std::invalid_argument(bind_err);
            }
            return baas::run_ocr_test_command(opts);
        }

        if (parsed.command_id == "ocr.serve") {
            baas::BAASOcrServeOptions opts;
            if (!baas::baas_bind_ocr_serve_options(parsed, opts, bind_err)) {
                throw std::invalid_argument(bind_err);
            }
            return baas::run_ocr_serve(opts, captured_ipc_token);
        }

        if (parsed.command_id == "mcp") {
            baas::BAASMcpOptions opts;
            if (!baas::baas_bind_mcp_options(parsed, opts, bind_err)) {
                return baas::report_mcp_failure(bind_err);
            }
            return baas::run_auto_fight_mcp_server(opts, BAAS_GIT_COMMIT, parsed.legacy_invocation);
        }

        if (parsed.command_id == "fight") {
            baas::BAASFightOptions opts;
            if (!baas::baas_bind_fight_options(parsed, opts, bind_err)) {
                throw std::invalid_argument(bind_err);
            }
            return run_fight_command(opts, captured_ipc_token);
        }

        std::cerr << "Unknown command: " << parsed.command_id << '\n';
        return 2;
    } catch (const std::invalid_argument& error) {
        if (parsed.command_id == "mcp") {
            return baas::report_mcp_failure(error.what());
        }
        std::cerr << error.what() << '\n';
        return parsed.command_id == "check" ? 1 : 2;
    } catch (const std::exception& error) {
        if (parsed.command_id == "mcp") {
            return baas::report_mcp_failure(error.what());
        }
        std::cerr << error.what() << '\n';
        return 1;
    }
}
