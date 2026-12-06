#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>
#else
#include <cerrno>
#include <csignal>
#include <sys/types.h>
#endif

#include "BAAS.h"
#include "BAASExceptions.h"
#include "BAASLogger.h"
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

std::filesystem::path utf8_to_path(std::string_view utf8)
{
    const std::u8string_view u8(reinterpret_cast<const char8_t*>(utf8.data()), utf8.size());
    return std::filesystem::path(u8);
}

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
    bool explicit_run_config = false;
    std::filesystem::path workflow_file;
    std::string workflow_name;
    std::string workflow_id;
    std::string run_id;
    std::string event_stream;
    std::optional<std::uint64_t> parent_pid;
    bool skip_enter_fight = false;
    bool show_help = false;
};

void print_usage(std::ostream& out)
{
    out << "Usage: BAAS_APP [options]\n"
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

CliOptions parse_cli_options(const std::vector<std::string>& args)
{
    CliOptions opts;
    auto require_value = [&](std::size_t& idx, const std::string& flag) -> const std::string& {
        if (idx + 1 >= args.size()) {
            throw std::invalid_argument("Missing value for argument: " + flag);
        }
        return args[++idx];
    };

    for (std::size_t i = 1; i < args.size(); ++i) {
        const std::string& arg = args[i];
        if (arg == "--help" || arg == "-h") {
            opts.show_help = true;
        } else if (arg == "--project-dir") {
            opts.project_dir = utf8_to_path(require_value(i, arg));
        } else if (arg == "--run-config") {
            opts.run_config = require_value(i, arg);
            opts.explicit_run_config = true;
        } else if (arg == "--workflow-file") {
            opts.workflow_file = utf8_to_path(require_value(i, arg));
        } else if (arg == "--workflow-name") {
            opts.workflow_name = require_value(i, arg);
        } else if (arg == "--workflow-id") {
            opts.workflow_id = require_value(i, arg);
        } else if (arg == "--run-id") {
            opts.run_id = require_value(i, arg);
        } else if (arg == "--event-stream") {
            opts.event_stream = require_value(i, arg);
        } else if (arg == "--parent-pid") {
            const std::string& val = require_value(i, arg);
            std::size_t pos = 0;
            const unsigned long long parsed = std::stoull(val, &pos);
            if (pos != val.size() || parsed == 0) {
                throw std::invalid_argument("Invalid --parent-pid value: " + val);
            }
            opts.parent_pid = static_cast<std::uint64_t>(parsed);
        } else if (arg == "--skip-enter-fight") {
            opts.skip_enter_fight = true;
        } else {
            throw std::invalid_argument("Unknown argument: " + arg);
        }
    }
    return opts;
}

bool is_process_alive(std::uint64_t pid) noexcept
{
#ifdef _WIN32
    HANDLE handle = OpenProcess(SYNCHRONIZE, FALSE, static_cast<DWORD>(pid));
    if (handle == nullptr) {
        return GetLastError() == ERROR_ACCESS_DENIED;
    }
    const DWORD wait_rc = WaitForSingleObject(handle, 0);
    CloseHandle(handle);
    return wait_rc == WAIT_TIMEOUT;
#else
    if (kill(static_cast<pid_t>(pid), 0) == 0) {
        return true;
    }
    return errno == EPERM;
#endif
}

struct SharedStopBridge {
    std::mutex mutex;
    baas::BAAS* session = nullptr;
    std::atomic<bool> stop_requested{false};

    void attach(baas::BAAS* s)
    {
        std::lock_guard<std::mutex> lock(mutex);
        session = s;
        if (stop_requested.load(std::memory_order_acquire) && session != nullptr) {
            session->stop();
        }
    }

    void detach()
    {
        std::lock_guard<std::mutex> lock(mutex);
        session = nullptr;
    }

    void trigger_stop()
    {
        stop_requested.store(true, std::memory_order_release);
        std::lock_guard<std::mutex> lock(mutex);
        if (session != nullptr) {
            session->stop();
        }
    }
};

std::string trim_ascii(std::string_view text)
{
    std::size_t first = 0;
    while (first < text.size() &&
           (text[first] == ' ' || text[first] == '\t' || text[first] == '\r' || text[first] == '\n')) {
        ++first;
    }
    std::size_t last = text.size();
    while (last > first &&
           (text[last - 1] == ' ' || text[last - 1] == '\t' || text[last - 1] == '\r' || text[last - 1] == '\n')) {
        --last;
    }
    return std::string(text.substr(first, last - first));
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
    const std::filesystem::path candidate = utf8_to_path(spec);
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

    const std::vector<std::string> utf8_args = collect_utf8_args(argc, argv);
    if (utf8_args.size() > 1 &&
        std::find(utf8_args.begin() + 1, utf8_args.end(), "--mcp") != utf8_args.end()) {
        baas::BAASLogger::set_global_mode(baas::LoggerMode::STDERR_ONLY);
        return baas::run_auto_fight_mcp_server(utf8_args, std::string(BAAS_GIT_COMMIT));
    }
    if (utf8_args.size() > 1 &&
        std::find(utf8_args.begin() + 1, utf8_args.end(), "--check") != utf8_args.end()) {
        baas::BAASLogger::set_global_mode(baas::LoggerMode::STDERR_ONLY);
        return baas::run_workflow_check_cli(
                utf8_args,
                std::string(BAAS_GIT_COMMIT),
                "BAAS_APP --check"
        );
    }

    CliOptions opts;
    try {
        opts = parse_cli_options(utf8_args);
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        print_usage(std::cerr);
        return 1;
    }

    if (opts.show_help) {
        print_usage(std::cout);
        return 0;
    }

    const bool headless_mode =
            opts.explicit_run_config ||
            !opts.workflow_file.empty() ||
            !opts.event_stream.empty() ||
            opts.parent_pid.has_value();

    auto stop_bridge = std::make_shared<SharedStopBridge>();

    try {
        if (opts.event_stream == "stdout") {
            baas::BAASLogger::set_global_mode(baas::LoggerMode::STDERR_ONLY);
        }

        baas::init_globals(opts.project_dir);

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
                        utf8_to_path(opts.event_stream),
                        opts.workflow_id,
                        baas::workflow_resources().identity,
                        run_id
                );
            }
        }

        struct ParentWatchdogGuard {
            std::mutex mutex;
            std::condition_variable cv;
            bool stopping = false;
            std::thread worker;

            void start(const std::shared_ptr<SharedStopBridge>& bridge, std::uint64_t watched_pid)
            {
                worker = std::thread([this, bridge, watched_pid]() {
                    std::unique_lock<std::mutex> lock(mutex);
                    while (!stopping) {
                        if (!is_process_alive(watched_pid)) {
                            lock.unlock();
                            bridge->trigger_stop();
                            return;
                        }
                        cv.wait_for(lock, std::chrono::milliseconds(200), [this]() { return stopping; });
                    }
                });
            }

            ~ParentWatchdogGuard()
            {
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    stopping = true;
                }
                cv.notify_all();
                if (worker.joinable()) {
                    worker.join();
                }
            }
        } parent_watchdog;
        if (opts.parent_pid.has_value()) {
            parent_watchdog.start(stop_bridge, *opts.parent_pid);
        }

        if (headless_mode) {
            std::thread([stop_bridge]() {
                std::string line;
                while (std::getline(std::cin, line)) {
                    const std::string cmd = trim_ascii(line);
                    if (cmd == "stop" || cmd == "{\"cmd\":\"stop\"}") {
                        stop_bridge->trigger_stop();
                        return;
                    }
                }
            }).detach();
        }

        std::unique_ptr<baas::BAAS> session;
        if (looks_like_json_file_path(opts.run_config)) {
            session = std::make_unique<baas::BAAS>(utf8_to_path(opts.run_config), "headless");
        } else {
            baas::BAAS::check_config(opts.run_config);
            session = std::make_unique<baas::BAAS>(opts.run_config);
        }

        struct SessionBridgeGuard {
            std::shared_ptr<SharedStopBridge> bridge;
            ~SessionBridgeGuard()
            {
                bridge->detach();
            }
        } guard{stop_bridge};
        stop_bridge->attach(session.get());

        baas::AutoFight fight(session.get());
        if (event_sink) {
            fight.set_event_sink(event_sink);
        }
        if (!opts.workflow_file.empty()) {
            fight.init_workflow_file(opts.workflow_file);
        } else if (!opts.workflow_name.empty()) {
            fight.init_workflow(utf8_to_path(opts.workflow_name));
        } else {
            fight.init_workflow();
        }

        fight.start_state_transition(opts.skip_enter_fight);
        return 0;
    } catch (const baas::HumanTakeOverError& e) {
        if (stop_bridge->stop_requested.load(std::memory_order_acquire)) {
            return 0;
        }
        if (baas::BAASGlobalLogger != nullptr) {
            baas::BAASGlobalLogger->BAASError(e.what());
        } else {
            std::cerr << e.what() << '\n';
        }
        return 1;
    } catch (const std::exception& e) {
        if (baas::BAASGlobalLogger != nullptr) {
            baas::BAASGlobalLogger->BAASError(e.what());
        } else {
            std::cerr << e.what() << '\n';
        }
        return 1;
    }
}
