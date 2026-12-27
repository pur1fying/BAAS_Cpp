#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <shellapi.h>
#endif

#include <nlohmann/json.hpp>

#include "BAAS.h"
#include "BAASExceptions.h"
#include "BAASLocalHttp.h"
#include "RuntimePaths.h"
#include "log/BAASLogSystem.h"
#include "log/BAASModuleLogger.h"
#include "cli/CliParser.h"
#include "cli/CrashReport.h"
#include "cli/InfoCommand.h"
#include "cli/OcrCommand.h"
#include "cli/OcrConnection.h"
#include "cli/OcrServeCommand.h"
#include "cli/ProcessControl.h"
#include "cli/VersionCommand.h"
#include "module/auto_fight/RuntimeEventSink.h"
#include "module/auto_fight/auto_fight.h"
#include "module/auto_fight/mcp/McpServer.h"
#include "module/auto_fight/workflow/WorkflowCheckCli.h"
#include "module/auto_fight/workflow/WorkflowResources.h"
#include "utils.h"
#include "utils/BAASRandomUtil.h"

#ifndef BAAS_GIT_COMMIT
#define BAAS_GIT_COMMIT "unknown"
#endif

namespace {

const auto kLog = baas::baas_get_logger("cli.main");

std::vector<std::string> collect_utf8_args(int argc, char** argv)
{
    std::vector<std::string> args;
#ifdef _WIN32
    int wargc = 0;
    LPWSTR* wargv = CommandLineToArgvW(GetCommandLineW(), &wargc);
    if (wargv != nullptr) {
        args.reserve(static_cast<std::size_t>(wargc));
        for (int i = 0; i < wargc; ++i) {
            const auto u8 = std::filesystem::path(wargv[i]).u8string();
            args.emplace_back(u8.begin(), u8.end());
        }
        LocalFree(wargv);
        return args;
    }
#endif
    args.reserve(static_cast<std::size_t>(argc));
    for (int i = 0; i < argc; ++i) {
        args.emplace_back(argv[i]);
    }
    return args;
}

struct CliOptions {
    std::filesystem::path project_dir;
    std::string run_config = "default_config";
    std::filesystem::path workflow_file;
    std::string workflow_name;
    std::string workflow_id;
    std::string run_id;
    std::string event_stream;
    int parent_pid = 0;
    bool skip_enter_fight = false;
};

void print_usage(std::ostream& out)
{
    out << "Usage: BAAS_APP [options]\n"
        << "  version [--json]          Show release version (aliases: --version, -V)\n"
        << "  info [--json]             Inspect runtime and resources\n"
        << "  ocr serve [--host IP] [--port N] [--runtime-file FILE]\n"
        << "  ocr run --lang L --image FILE [--single-line] [--json]\n"
        << "  ocr test [--lang L] [--json]\n"
        << "  fight [options]           Start one isolated fight\n"
        << "  check | mcp               Validate a workflow or start the authoring server\n"
        << "  --check                   Exclusive headless workflow validation mode (no device init)\n"
        << "  --mcp                     Exclusive auto-fight MCP authoring server mode (no device init)\n"
        << "  --project-dir <dir>       Override BAAS runtime root directory\n"
        << "  --run-config <path|name>  Path to JSON run config or config directory name\n"
        << "  --workflow-file <path>    Explicit path to auto-fight workflow JSON file\n"
        << "  --workflow-name <name>    Workflow name under resource/auto_fight_workflow\n"
        << "  --workflow-id <id>        Workflow identifier stamped in Contract A events\n"
        << "  --run-id <id>             Run identifier stamped in Contract A events\n"
        << "  --event-stream <target>   Emit Contract A NDJSON to 'stdout' or a file path\n"
        << "  --parent-pid <pid>        Stop automatically if parent process exits\n"
        << "  --skip-enter-fight        Wait for fight HUD directly without formation navigation\n";
}

CliOptions fight_options(const baas::CliRequest& request)
{
    CliOptions opts;
    opts.project_dir = baas::RuntimePaths::resolve_project_dir(baas::utf8_to_path(request.value("--project-dir")));
    opts.run_config = request.value("--run-config", "default_config");
    opts.workflow_file = baas::utf8_to_path(request.value("--workflow-file"));
    opts.workflow_name = request.value("--workflow-name");
    opts.workflow_id = request.value("--workflow-id");
    opts.run_id = request.value("--run-id");
    opts.event_stream = request.value("--event-stream");
    opts.parent_pid = request.number("--parent-pid", 0, 1, 2147483647);
    opts.skip_enter_fight = request.options.contains("--skip-enter-fight");
    return opts;
}

std::string default_run_id()
{
    const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
    return "run-" + std::to_string(now_ms) + "-" +
           std::to_string(baas::BAASRandomUtil::genRandInt(1000, 999999));
}

bool looks_like_json_file_path(const std::string& spec)
{
    const std::filesystem::path candidate = baas::utf8_to_path(spec);
    if (std::filesystem::is_regular_file(candidate)) {
        return true;
    }
    return candidate.extension() == ".json" || candidate.has_parent_path();
}

} // namespace

int main(int argc, char** argv)
{
#ifdef _WIN32
    SetConsoleOutputCP(CP_UTF8);
    SetConsoleCP(CP_UTF8);
#endif

    struct LoggerGuard {
        ~LoggerGuard()
        {
            baas::BAASLogSystem::shutdown();
        }
    } logger_guard;
    const std::vector<std::string> utf8_args = collect_utf8_args(argc, argv);
    CliOptions opts;
    std::unique_ptr<baas::IOcrBackend> remote;
    baas::CliRequest request;
    try {
        baas::consume_ipc_environment();
        baas::parse_cli(utf8_args, request);
        using Command = baas::CliCommand;
        if (request.command == Command::OCR_SERVE || request.command == Command::FIGHT ||
            request.command == Command::MCP) {
            baas::install_crash_report();
        }
        switch (request.command) {
            case Command::HELP:
                print_usage(std::cout);
                return 0;
            case Command::VERSION:
                return baas::run_version_command(request.options.contains("--json"));
            case Command::INFO:
                return baas::run_info_command(request);
            case Command::OCR_SERVE:
                return baas::run_ocr_serve(request);
            case Command::OCR_RUN:
            case Command::OCR_TEST:
                return baas::run_ocr_command(request);
            case Command::MCP:
                return baas::run_auto_fight_mcp_server(request.arguments, BAAS_GIT_COMMIT, request.legacy);
            case Command::CHECK:
                return baas::run_workflow_check_cli(request.arguments, BAAS_GIT_COMMIT, "BAAS_APP --check");
            case Command::FIGHT:
                opts = fight_options(request);
                {
                    const auto mode = request.value("--log-mode", "stderr");
                    const auto format = request.value("--log-format", "text");
                    if ((mode != "stderr" && mode != "file" && mode != "null") ||
                        (format != "text" && format != "json")) {
                        throw std::invalid_argument("Invalid logging option");
                    }
                    baas::BAASLogConfig log_cfg;
                    log_cfg.role = "fight";
                    log_cfg.run_id = opts.run_id;
                    log_cfg.stderr_format =
                            (format == "json") ? baas::BAASLogFormat::JSONL : baas::BAASLogFormat::TEXT;
                    log_cfg.file_format = log_cfg.stderr_format;
                    if (mode == "null") {
                        log_cfg.mode = baas::BAASLogMode::NULL_SINK;
                    } else if (mode == "file") {
                        log_cfg.mode = baas::BAASLogMode::FILE_ONLY;
                        log_cfg.log_dir = baas::RuntimePaths::from_project_dir(opts.project_dir).output_dir;
                    } else {
                        log_cfg.mode = baas::BAASLogMode::STDERR_ONLY;
                    }
                    baas::BAASLogSystem::init(log_cfg);
                }
                remote = baas::connect_ocr(request);
                break;
        }
    } catch (const std::invalid_argument& error) {
        if (request.command == baas::CliCommand::MCP) {
            return baas::report_mcp_failure(error.what());
        }
        std::cerr << error.what() << '\n';
        return request.command == baas::CliCommand::CHECK ? 1 : 2;
    } catch (const std::exception& error) {
        if (request.command == baas::CliCommand::MCP) {
            return baas::report_mcp_failure(error.what());
        }
        std::cerr << error.what() << '\n';
        return 1;
    }

    std::atomic<bool> stop_requested = false;
    try {
        baas::ProcessControl control(opts.parent_pid);
        baas::init_globals(opts.project_dir, !remote);

        std::shared_ptr<baas::RuntimeEventSink> event_sink;
        if (!opts.event_stream.empty()) {
            const std::string run_id = opts.run_id.empty() ? default_run_id() : opts.run_id;
            if (opts.event_stream == "stdout") {
                event_sink = baas::RuntimeEventSink::to_stdout(
                        opts.workflow_id,
                        baas::workflow_resources().identity,
                        run_id
                );
            } else {
                event_sink = baas::RuntimeEventSink::to_file(
                        baas::utf8_to_path(opts.event_stream),
                        opts.workflow_id,
                        baas::workflow_resources().identity,
                        run_id
                );
            }
        }

        std::unique_ptr<baas::BAAS> session;
        if (looks_like_json_file_path(opts.run_config)) {
            session = std::make_unique<baas::BAAS>(baas::utf8_to_path(opts.run_config), "headless");
        } else {
            baas::BAAS::check_config(opts.run_config);
            session = std::make_unique<baas::BAAS>(opts.run_config);
        }

        session->set_ocr_backend(std::move(remote));
        std::jthread watcher([&](std::stop_token cancelled) {
            control.wait(cancelled);
            if (!cancelled.stop_requested()) {
                stop_requested = true;
                session->stop();
            }
        });

        baas::AutoFight fight(session.get());
        if (event_sink) {
            fight.set_event_sink(event_sink);
        }
        if (!opts.workflow_file.empty()) {
            fight.init_workflow_file(opts.workflow_file);
        } else if (!opts.workflow_name.empty()) {
            fight.init_workflow(baas::utf8_to_path(opts.workflow_name));
        } else {
            fight.init_workflow();
        }

        fight.start_state_transition(opts.skip_enter_fight);
        return 0;
    } catch (const baas::MissingAssetError& error) {
        std::cerr << nlohmann::json{
            {"error_code", "MISSING_ASSET"}, {"asset_id", "yolo-models"}, {"message", error.what()}
        }.dump() << '\n';
        return 3;
    } catch (const baas::HumanTakeOverError& e) {
        if (stop_requested.load(std::memory_order_acquire)) {
            return 0;
        }
        if (baas::BAASLogSystem::is_initialized()) {
            BAAS_LOG_ERROR(kLog, "fight.human_takeover", "error", e.what());
            baas::BAASLogSystem::flush();
        } else {
            std::cerr << e.what() << '\n';
        }
        return 1;
    } catch (const std::exception& e) {
        if (baas::BAASLogSystem::is_initialized()) {
            BAAS_LOG_ERROR(kLog, "fight.fatal_error", "error", e.what());
            baas::BAASLogSystem::flush();
        } else {
            std::cerr << e.what() << '\n';
        }
        return 1;
    }
}
