// Verify Win32 <wingdi.h> ERROR macro safety on all public CLI headers.
#define ERROR 0

#include "cli/BAASCheckCommand.h"
#include "cli/BAASCliArgs.h"
#include "cli/BAASCliCommandSpec.h"
#include "cli/BAASCliCommands.h"
#include "cli/BAASCliCore.h"
#include "cli/BAASCliHelpFormatter.h"
#include "cli/BAASCliInfoVersion.h"
#include "cli/BAASFightCommand.h"
#include "cli/BAASInfoCommand.h"
#include "cli/BAASMcpCommand.h"
#include "cli/BAASOcrCommand.h"
#include "cli/BAASVersionCommand.h"

#undef ERROR

#if defined(SIMDUTF_H)
#error "BAAS::CliCore public headers must not leak <simdutf.h>!"
#endif
#if defined(SPDLOG_VERSION) || defined(SPDLOG_H)
#error "BAAS::CliCore public headers must not leak <spdlog/*>!"
#endif
#if defined(CPPHTTPLIB_HTTPLIB_H)
#error "BAAS::CliCore public headers must not leak <httplib.h>!"
#endif
#if defined(OPENCV_ALL_HPP) || defined(OPENCV_CORE_HPP) || defined(CV_VERSION)
#error "BAAS::CliCore public headers must not leak OpenCV!"
#endif
#if defined(_WINDOWS_) || defined(WIN32_LEAN_AND_MEAN)
#error "BAAS::CliCore public headers must not leak <windows.h>!"
#endif
#if defined(BAAS_CPP_BAASLOGGER_H_)
#error "BAAS::CliCore public headers must not leak legacy BAASLogger.h!"
#endif

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <random>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

void require(
        bool condition,
        const std::string& message,
        const char* file,
        int line
)
{
    if (!condition) {
        throw std::runtime_error(
                std::string(file) + ":" + std::to_string(line) + " assertion failed: " + message
        );
    }
}

#define REQUIRE(cond, msg) require((cond), (msg), __FILE__, __LINE__)

class ScopedTempDir {
public:
    explicit ScopedTempDir(const std::string& prefix)
    {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        std::random_device rd;
        path_ = std::filesystem::temp_directory_path() /
                (prefix + "_" + std::to_string(stamp) + "_" + std::to_string(rd()));
        std::filesystem::create_directories(path_);
    }

    ~ScopedTempDir()
    {
        std::error_code ec;
        std::filesystem::remove_all(path_, ec);
    }

    ScopedTempDir(const ScopedTempDir&) = delete;
    ScopedTempDir& operator=(const ScopedTempDir&) = delete;

    [[nodiscard]] const std::filesystem::path& path() const noexcept
    {
        return path_;
    }

private:
    std::filesystem::path path_;
};

bool contains_text(const std::string& haystack, const std::string& needle)
{
    return haystack.find(needle) != std::string::npos;
}

const baas::BAASCliCommandSpec* find_spec_by_id(std::string_view id)
{
    for (const auto& ref : baas::baas_cli_root_commands()) {
        if (ref.get().id == id) {
            return &ref.get();
        }
        for (const auto& sub : ref.get().subcommands) {
            if (sub.id == id) {
                return &sub;
            }
        }
    }
    return nullptr;
}

void test_lexing_and_double_dash_edge_cases()
{
    // Inline '=' splits on the first '=', negative integers parse as values,
    // bare '-' and tokens after '--' parse as positionals.
    const auto r1 = baas::baas_cli_parse({
        "BAAS_APP", "ocr", "run",
        "--lang", "en-us",
        "--image", "sample.png",
        "--gpu-id", "-1",
        "--candidates=a=b=c"
    });
    REQUIRE(r1.ok() && r1.string_value("--candidates") == "a=b=c" && r1.i64_value("--gpu-id") == -1,
            "First '=' split and negative integer option value must parse");

    const auto r2 = baas::baas_cli_parse({
        "BAAS_APP", "check", "--server", "CN", "--language", "zh-cn", "-"
    });
    REQUIRE(r2.ok() && r2.positionals.size() == 1 && r2.positionals[0] == "-",
            "Bare '-' must parse as positional");

    const auto r3 = baas::baas_cli_parse({
        "BAAS_APP", "check", "--server", "CN", "--language", "zh-cn", "--", "--help"
    });
    REQUIRE(r3.ok() && r3.positionals.size() == 1 && r3.positionals[0] == "--help",
            "'--help' after '--' must parse as positional, not help");

    const auto r4 = baas::baas_cli_parse({
        "BAAS_APP", "check", "--server", "CN", "--language", "zh-cn", "-123"
    });
    REQUIRE(r4.ok() && r4.positionals.size() == 1 && r4.positionals[0] == "-123",
            "Negative number positional must not be parsed as short option");

    const auto missing = baas::baas_cli_parse({
        "BAAS_APP", "ocr", "serve", "--host", "--port", "8080"
    });
    REQUIRE(!missing.ok() && missing.exit_code == 2 && contains_text(missing.error_message, "Missing value for --host"),
            "Option value must not consume subsequent '--' flag");
}

void test_all_commands_and_option_groups()
{
    std::string err;

    // 1. version
    {
        const auto res = baas::baas_cli_parse({"BAAS_APP", "version", "--json"});
        REQUIRE(res.ok() && res.command_id == "version" && !res.legacy_invocation, "version --json must parse");
        baas::BAASVersionOptions opts;
        REQUIRE(baas::baas_bind_version_options(res, opts, err) && opts.output.json, "version bind failed");
    }

    // 2. info
    {
        const auto res = baas::baas_cli_parse({"BAAS_APP", "info", "--json", "--project-dir=/opt/baas"});
        REQUIRE(res.ok() && res.command_id == "info", "info --json --project-dir= must parse");
        baas::BAASInfoOptions opts;
        REQUIRE(baas::baas_bind_info_options(res, opts, err), "info bind failed");
        REQUIRE(opts.output.json && opts.project.project_dir == "/opt/baas", "info fields mismatch");
    }

    // 3. check (file, --stdin, and '--' dash-prefixed filename)
    {
        const auto res = baas::baas_cli_parse({
            "BAAS_APP", "check", "--server=Global", "--language", "ko-kr",
            "--error-mode=first", "--", "-weird-axis.json"
        });
        REQUIRE(res.ok() && res.command_id == "check", "check with '--' file must parse");
        baas::BAASCheckOptions opts;
        REQUIRE(baas::baas_bind_check_options(res, opts, err), "check bind failed");
        REQUIRE(opts.server == "Global" && opts.language == "ko-kr" && opts.error_mode == "first" &&
                        !opts.use_stdin && opts.workflow_file == "-weird-axis.json",
                "check options mismatch");

        const auto res_stdin = baas::baas_cli_parse({
            "BAAS_APP", "check", "--server", "CN", "--language", "zh-cn", "--stdin"
        });
        REQUIRE(res_stdin.ok(), "check --stdin must parse");
        baas::BAASCheckOptions stdin_opts;
        REQUIRE(baas::baas_bind_check_options(res_stdin, stdin_opts, err) &&
                        stdin_opts.use_stdin && stdin_opts.workflow_file.empty() && stdin_opts.error_mode == "all",
                "check --stdin options mismatch");
    }

    // 4. fight (OS-native control handles/fds + logging + supervision + workflow + OCR client)
    {
        std::vector<std::string> fight_args = {
            "BAAS_APP", "fight",
            "--project-dir", "D:/baas",
            "--run-config=custom.json",
            "--workflow-file", "axis.json",
            "--workflow-id", "wf-1",
            "--run-id", "run-9",
            "--event-stream", "stdout",
            "--skip-enter-fight",
            "--ocr-server=http://127.0.0.1:18080",
            "--runtime-file", "rt.json",
            "--parent-pid", "4321",
            "--log-mode", "stderr_and_file",
            "--log-format", "json",
            "--log-dir", "D:/logs",
            "--log-level", "debug"
        };
#ifdef _WIN32
        fight_args.push_back("--control-in-handle");
        fight_args.push_back("120");
        fight_args.push_back("--control-out-handle");
        fight_args.push_back("124");
#else
        fight_args.push_back("--control-in-fd");
        fight_args.push_back("3");
        fight_args.push_back("--control-out-fd=4");
#endif
        const auto res = baas::baas_cli_parse(fight_args);
        REQUIRE(res.ok() && res.command_id == "fight", "fight full options must parse: " + res.error_message);
        baas::BAASFightOptions opts;
        REQUIRE(baas::baas_bind_fight_options(res, opts, err), "fight bind failed: " + err);
        REQUIRE(opts.project.project_dir == "D:/baas" && opts.run_config == "custom.json" &&
                        opts.workflow_file == "axis.json" && opts.workflow_id == "wf-1" &&
                        opts.run_id == "run-9" && opts.event_stream == "stdout" && opts.skip_enter_fight,
                "fight workflow fields mismatch");
        REQUIRE(opts.ocr_client.ocr_server == "http://127.0.0.1:18080" &&
                        opts.ocr_client.runtime_file == "rt.json",
                "fight OCR client fields mismatch");
        REQUIRE(opts.supervision.has_parent_pid && opts.supervision.parent_pid == 4321,
                "fight supervision fields mismatch");
        REQUIRE(opts.logging.log_mode == "stderr_and_file" && opts.logging.log_format == "json" &&
                        opts.logging.log_dir == "D:/logs" && opts.logging.log_level == "debug",
                "fight logging fields mismatch");
        REQUIRE(opts.control.control_mode == "inherited_handles",
                "fight native control handles/fds must auto-select inherited_handles");
#ifdef _WIN32
        REQUIRE(opts.control.control_in_handle == 120 && opts.control.control_out_handle == 124,
                "fight Win32 control handles mismatch");
#else
        REQUIRE(opts.control.control_in_fd == 3 && opts.control.control_out_fd == 4,
                "fight POSIX control fds mismatch");
#endif
    }

    // 5. ocr run (local with negative --gpu-id -1 and remote)
    {
        const auto res = baas::baas_cli_parse({
            "BAAS_APP", "ocr", "run",
            "--lang", "en-us",
            "--image", "sample.png",
            "--gpu-id", "-1",
            "--single-line",
            "--candidates=0123=456",
            "--json"
        });
        REQUIRE(res.ok() && res.command_id == "ocr.run", "ocr run local must parse");
        baas::BAASOcrRunOptions opts;
        REQUIRE(baas::baas_bind_ocr_run_options(res, opts, err), "ocr run bind failed");
        REQUIRE(opts.lang == "en-us" && opts.image == "sample.png" && opts.has_gpu_id &&
                        opts.gpu_id == -1 && opts.single_line && opts.candidates == "0123=456" && opts.output.json,
                "ocr run fields mismatch");

        const auto remote = baas::baas_cli_parse({
            "BAAS_APP", "ocr", "run",
            "--lang=zh-cn",
            "--image=img.png",
            "--server-url=http://127.0.0.1:9000"
        });
        REQUIRE(remote.ok(), "ocr run remote must parse");
        baas::BAASOcrRunOptions remote_opts;
        REQUIRE(baas::baas_bind_ocr_run_options(remote, remote_opts, err) &&
                        remote_opts.ocr_client.server_url == "http://127.0.0.1:9000" && !remote_opts.has_gpu_id,
                "ocr run remote fields mismatch");
    }

    // 6. ocr test
    {
        const auto res = baas::baas_cli_parse({
            "BAAS_APP", "ocr", "test", "--json", "--lang", "ja-jp", "--gpu-id=-1"
        });
        REQUIRE(res.ok() && res.command_id == "ocr.test", "ocr test must parse");
        baas::BAASOcrTestOptions opts;
        REQUIRE(baas::baas_bind_ocr_test_options(res, opts, err) &&
                        opts.output.json && opts.lang == "ja-jp" && opts.gpu_id == -1,
                "ocr test options mismatch");
    }

    // 7. ocr serve (loopback hosts including [::1] -> ::1 normalization, CLI-BUG-05)
    {
        const auto res = baas::baas_cli_parse({
            "BAAS_APP", "ocr", "serve",
            "--host", "[::1]",
            "--port", "0",
            "--max-queue", "64",
            "--runtime-file", "ocr.runtime.json",
            "--parent-pid", "999",
            "--log-mode", "file",
            "--log-format", "json",
            "--log-dir", "/var/log/baas",
            "--log-level", "warn",
            "--control-mode", "guarded_stdio"
        });
        REQUIRE(res.ok() && res.command_id == "ocr.serve", "ocr serve [::1] must parse: " + res.error_message);
        baas::BAASOcrServeOptions opts;
        REQUIRE(baas::baas_bind_ocr_serve_options(res, opts, err), "ocr serve bind failed");
        REQUIRE(opts.host == "::1" && opts.port == 0 && opts.max_queue == 64 &&
                        opts.runtime_file == "ocr.runtime.json" && opts.supervision.parent_pid == 999 &&
                        opts.logging.log_mode == "file" && opts.logging.log_format == "json" &&
                        opts.logging.log_dir == "/var/log/baas" && opts.logging.log_level == "warn" &&
                        opts.control.control_mode == "guarded_stdio",
                "ocr serve fields or [::1] normalization mismatch");

        for (const std::string& bad_host : {"0.0.0.0", "192.168.1.50", "example.com"}) {
            const auto bad = baas::baas_cli_parse({"BAAS_APP", "ocr", "serve", "--host", bad_host});
            REQUIRE(!bad.ok() && bad.exit_code == 2, "ocr serve must reject non-loopback host " + bad_host);
        }
    }

    // 8. mcp (stdio & loopback http variants + CLI-BUG-04 guarded_stdio rejection on stdio)
    {
        std::vector<std::string> mcp_args = {
            "BAAS_APP", "mcp", "--workspace", "/ws", "--transport", "stdio",
            "--log-mode", "file", "--log-format", "json", "--log-dir", "/logs", "--log-level", "trace"
        };
#ifdef _WIN32
        mcp_args.push_back("--control-in-handle");
        mcp_args.push_back("100");
        mcp_args.push_back("--control-out-handle");
        mcp_args.push_back("104");
#else
        mcp_args.push_back("--control-in-fd");
        mcp_args.push_back("5");
        mcp_args.push_back("--control-out-fd");
        mcp_args.push_back("6");
#endif
        const auto stdio_res = baas::baas_cli_parse(mcp_args);
        REQUIRE(stdio_res.ok() && stdio_res.command_id == "mcp", "mcp stdio must parse: " + stdio_res.error_message);
        baas::BAASMcpOptions opts;
        REQUIRE(baas::baas_bind_mcp_options(stdio_res, opts, err), "mcp stdio bind failed");
        REQUIRE(opts.workspace == "/ws" && opts.transport == "stdio" &&
                        opts.logging.log_mode == "file" && opts.logging.log_level == "trace" &&
                        opts.control.control_mode == "inherited_handles",
                "mcp stdio options mismatch");

        // CLI-BUG-04: stdio + guarded_stdio must be rejected at CLI parse time, while http + guarded_stdio succeeds.
        const auto bad_guarded = baas::baas_cli_parse({
            "BAAS_APP", "mcp", "--workspace", "/ws", "--transport", "stdio",
            "--control-mode", "guarded_stdio"
        });
        REQUIRE(!bad_guarded.ok() && bad_guarded.command_id == "mcp" && bad_guarded.exit_code == 1,
                "mcp stdio + guarded_stdio must be rejected with exit 1");

        const auto ok_http_guarded = baas::baas_cli_parse({
            "BAAS_APP", "mcp", "--workspace", "/ws", "--transport", "http",
            "--control-mode", "guarded_stdio"
        });
        REQUIRE(ok_http_guarded.ok(), "mcp http + guarded_stdio must succeed");

        for (const std::string& host : {"127.0.0.1", "localhost", "::1", "[::1]"}) {
            const auto http_res = baas::baas_cli_parse({
                "BAAS_APP", "mcp", "--workspace=/ws", "--transport=http",
                "--host=" + host, "--port=0", "--require-auth"
            });
            REQUIRE(http_res.ok(), "mcp loopback host must be accepted: " + host);
        }
    }
}

void test_numeric_boundaries_enums_and_constraints()
{
    // from_chars boundaries, overflow, and "-0" rejection (Quirk-1)
    REQUIRE(baas::baas_cli_parse({"BAAS_APP", "fight", "--parent-pid", "1"}).ok(), "parent-pid min=1");
    REQUIRE(baas::baas_cli_parse({"BAAS_APP", "fight", "--parent-pid", "2147483647"}).ok(), "parent-pid max");
    for (const std::string& bad : {"0", "-0", "-1", "2147483648", "99999999999999999999", "12abc", "abc"}) {
        const auto r = baas::baas_cli_parse({"BAAS_APP", "fight", "--parent-pid", bad});
        REQUIRE(!r.ok() && r.exit_code == 2, "parent-pid must reject " + bad);
    }

    REQUIRE(baas::baas_cli_parse({"BAAS_APP", "ocr", "test", "--gpu-id", "-1"}).ok(), "gpu-id min=-1");
    REQUIRE(baas::baas_cli_parse({"BAAS_APP", "ocr", "test", "--gpu-id", "65535"}).ok(), "gpu-id max=65535");
    for (const std::string& bad : {"-0", "-2", "65536", "1.5"}) {
        const auto r = baas::baas_cli_parse({"BAAS_APP", "ocr", "test", "--gpu-id", bad});
        REQUIRE(!r.ok() && r.exit_code == 2, "gpu-id must reject " + bad);
    }

    REQUIRE(baas::baas_cli_parse({"BAAS_APP", "ocr", "serve", "--port", "0", "--max-queue", "2"}).ok(), "serve min bounds");
    REQUIRE(baas::baas_cli_parse({"BAAS_APP", "ocr", "serve", "--port", "65535", "--max-queue", "64"}).ok(), "serve max bounds");
    REQUIRE(!baas::baas_cli_parse({"BAAS_APP", "ocr", "serve", "--port", "-0"}).ok(), "-0 port rejected");
    REQUIRE(!baas::baas_cli_parse({"BAAS_APP", "ocr", "serve", "--port", "-1"}).ok(), "negative port rejected");
    REQUIRE(!baas::baas_cli_parse({"BAAS_APP", "ocr", "serve", "--port", "65536"}).ok(), "port > 65535 rejected");
    REQUIRE(!baas::baas_cli_parse({"BAAS_APP", "ocr", "serve", "--max-queue", "1"}).ok(), "max-queue < 2 rejected");
    REQUIRE(!baas::baas_cli_parse({"BAAS_APP", "ocr", "serve", "--max-queue", "65"}).ok(), "max-queue > 64 rejected");

    // CLI-BUG-06: UINT64_MAX (INVALID_HANDLE_VALUE) rejected, OS-mismatched handles/fds rejected at parse time!
    const std::string u64_max = std::to_string((std::numeric_limits<std::uint64_t>::max)());
    const std::string max_valid_handle = std::to_string(baas::kBAASMaxControlHandle);
#ifdef _WIN32
    REQUIRE(baas::baas_cli_parse({
        "BAAS_APP", "fight", "--control-in-handle", "1", "--control-out-handle", max_valid_handle
    }).ok(), "max valid control handle must pass on Windows");
    REQUIRE(!baas::baas_cli_parse({
        "BAAS_APP", "fight", "--control-in-handle", "1", "--control-out-handle", u64_max
    }).ok(), "UINT64_MAX (INVALID_HANDLE_VALUE) must be rejected");
    {
        const auto os_err_fight = baas::baas_cli_parse({
            "BAAS_APP", "fight", "--control-in-fd", "3", "--control-out-fd", "4"
        });
        REQUIRE(!os_err_fight.ok() && os_err_fight.exit_code == 2,
                "POSIX --control-*-fd must be rejected on Windows with exit 2");
        const auto os_err_mcp = baas::baas_cli_parse({
            "BAAS_APP", "mcp", "--workspace", "/ws", "--control-in-fd", "3", "--control-out-fd", "4"
        });
        REQUIRE(!os_err_mcp.ok() && os_err_mcp.command_id == "mcp" && os_err_mcp.exit_code == 1,
                "POSIX --control-*-fd on mcp must be rejected on Windows with exit 1");
    }
#else
    REQUIRE(baas::baas_cli_parse({
        "BAAS_APP", "fight", "--control-in-fd", "3", "--control-out-fd", "4"
    }).ok(), "POSIX fds must pass on POSIX");
    REQUIRE(!baas::baas_cli_parse({
        "BAAS_APP", "fight", "--control-in-fd", "-0", "--control-out-fd", "4"
    }).ok(), "-0 fd must be rejected");
    {
        const auto os_err_fight = baas::baas_cli_parse({
            "BAAS_APP", "fight", "--control-in-handle", "10", "--control-out-handle", "12"
        });
        REQUIRE(!os_err_fight.ok() && os_err_fight.exit_code == 2,
                "Win32 --control-*-handle must be rejected on POSIX with exit 2");
    }
#endif
    for (const std::string& bad : std::vector<std::string>{"0", "-1", u64_max, "18446744073709551616", "0x10"}) {
        const auto r = baas::baas_cli_parse({
            "BAAS_APP", "fight", "--control-in-handle", bad, "--control-out-handle", "2"
        });
        REQUIRE(!r.ok() && r.exit_code == 2, "control-in-handle must reject " + bad);
    }

    // Enum rejections
    REQUIRE(!baas::baas_cli_parse({"BAAS_APP", "fight", "--log-mode", "console"}).ok(), "invalid log-mode");
    REQUIRE(!baas::baas_cli_parse({"BAAS_APP", "fight", "--log-format", "xml"}).ok(), "invalid log-format");
    REQUIRE(!baas::baas_cli_parse({"BAAS_APP", "fight", "--log-level", "verbose"}).ok(), "invalid log-level");
    REQUIRE(!baas::baas_cli_parse({"BAAS_APP", "fight", "--control-mode", "pipe"}).ok(), "invalid control-mode");
    REQUIRE(baas::baas_cli_parse({"BAAS_APP", "ocr", "test", "--lang", "bad"}).exit_code == 2, "ocr test bad lang");
    REQUIRE(baas::baas_cli_parse({"BAAS_APP", "ocr", "test", "--lang", "check"}).exit_code == 2, "ocr test check lang");
    REQUIRE(baas::baas_cli_parse({"BAAS_APP", "ocr", "test", "--gpu-id", "-00"}).exit_code == 2,
            "ocr test must reject negative-zero -00");
    REQUIRE(baas::baas_cli_parse({"BAAS_APP", "ocr", "serve", "--port", "-000"}).exit_code == 2,
            "ocr serve must reject negative-zero -000");
    REQUIRE(baas::baas_cli_parse({
        "BAAS_APP", "check", "--server", "CN", "--language", "zh-cn", "--error-mode", "invalid", "--stdin"
    }).exit_code == 1, "check invalid error-mode must exit 1");

    // Mutual exclusion, required, needs, and semantic checks
    REQUIRE(baas::baas_cli_parse({
        "BAAS_APP", "fight", "--workflow-file", "a.json", "--workflow-name", "b"
    }).exit_code == 2, "workflow-file & workflow-name mutually exclusive");
    REQUIRE(baas::baas_cli_parse({"BAAS_APP", "info", "--json", "--json"}).exit_code == 2, "duplicate option rejected");
    REQUIRE(baas::baas_cli_parse({"BAAS_APP", "ocr", "run"}).exit_code == 2, "ocr run requires --lang and --image");
    REQUIRE(baas::baas_cli_parse({
        "BAAS_APP", "ocr", "run", "--lang", "en-us", "--image", "a.png", "--server-url", "http://127.0.0.1:80", "--gpu-id", "0"
    }).exit_code == 2, "ocr run forbids --gpu-id with remote server");
    REQUIRE(baas::baas_cli_parse({
        "BAAS_APP", "ocr", "serve", "--parent-pid", "100", "--no-auth"
    }).exit_code == 2, "ocr serve forbids --no-auth with --parent-pid");

    // Control handle pair, conflict, and mode rules
    REQUIRE(!baas::baas_cli_parse({"BAAS_APP", "fight", "--control-in-handle", "10"}).ok(), "half handle pair rejected");
    REQUIRE(!baas::baas_cli_parse({"BAAS_APP", "fight", "--control-in-fd", "3"}).ok(), "half fd pair rejected");
    REQUIRE(!baas::baas_cli_parse({
        "BAAS_APP", "fight", "--control-in-handle", "10", "--control-out-handle", "10"
    }).ok(), "identical in/out handle rejected");
    REQUIRE(!baas::baas_cli_parse({
        "BAAS_APP", "fight", "--control-in-handle", "10", "--control-out-handle", "12",
        "--control-in-fd", "3", "--control-out-fd", "4"
    }).ok(), "mixing handles and fds rejected");
    REQUIRE(!baas::baas_cli_parse({
        "BAAS_APP", "fight", "--control-mode", "inherited_handles"
    }).ok(), "inherited_handles without handles/fds rejected");
    REQUIRE(!baas::baas_cli_parse({
        "BAAS_APP", "fight", "--control-mode", "guarded_stdio",
        "--control-in-handle", "10", "--control-out-handle", "12"
    }).ok(), "guarded_stdio combined with handles rejected");

    // Direct baas_bind_control_handle_options defensive rejection
    {
        baas::BAASControlHandleOptions ctrl;
        std::string ctrl_err;

        baas::BAASCliParseResult half_handle;
        half_handle.values.push_back({"--control-in-handle", std::uint64_t{10}});
        REQUIRE(!baas::baas_bind_control_handle_options(half_handle, ctrl, ctrl_err) && !ctrl_err.empty(),
                "Direct binder must reject half Win32 handle pair");

        baas::BAASCliParseResult half_fd;
        half_fd.values.push_back({"--control-out-fd", std::int64_t{4}});
        ctrl_err.clear();
        REQUIRE(!baas::baas_bind_control_handle_options(half_fd, ctrl, ctrl_err) && !ctrl_err.empty(),
                "Direct binder must reject half POSIX fd pair");

        baas::BAASCliParseResult mixed;
        mixed.values.push_back({"--control-in-handle", std::uint64_t{10}});
        mixed.values.push_back({"--control-out-handle", std::uint64_t{12}});
        mixed.values.push_back({"--control-in-fd", std::int64_t{3}});
        mixed.values.push_back({"--control-out-fd", std::int64_t{4}});
        ctrl_err.clear();
        REQUIRE(!baas::baas_bind_control_handle_options(mixed, ctrl, ctrl_err) && !ctrl_err.empty(),
                "Direct binder must reject mixed handle and fd pairs");

        baas::BAASCliParseResult invalid_handle;
        invalid_handle.values.push_back({"--control-in-handle", std::uint64_t{1}});
        invalid_handle.values.push_back({"--control-out-handle", (std::numeric_limits<std::uint64_t>::max)()});
        ctrl_err.clear();
        REQUIRE(!baas::baas_bind_control_handle_options(invalid_handle, ctrl, ctrl_err) && !ctrl_err.empty(),
                "Direct binder must reject UINT64_MAX handle");
    }

    // check positional, empty positional (CLI-BUG-15), and required checks (exit code 1)
    REQUIRE(baas::baas_cli_parse({"BAAS_APP", "check", "--server", "CN", "--stdin"}).exit_code == 1,
            "check requires --language");
    REQUIRE(baas::baas_cli_parse({"BAAS_APP", "check", "--server", "CN", "--language", "zh-cn"}).exit_code == 1,
            "check requires --stdin or <file>");
    REQUIRE(baas::baas_cli_parse({"BAAS_APP", "check", "--server", "CN", "--language", "zh-cn", ""}).exit_code == 1,
            "check must reject empty positional argument (CLI-BUG-15)");
    REQUIRE(baas::baas_cli_parse({
        "BAAS_APP", "check", "--server", "CN", "--language", "zh-cn", "--stdin", "a.json"
    }).exit_code == 1, "check forbids both --stdin and <file>");
    REQUIRE(baas::baas_cli_parse({
        "BAAS_APP", "check", "--server", "CN", "--language", "zh-cn", "a.json", "b.json"
    }).exit_code == 1, "check forbids multiple files");

    // mcp checks (exit code 1)
    REQUIRE(baas::baas_cli_parse({"BAAS_APP", "mcp", "--transport", "stdio"}).exit_code == 1, "mcp requires --workspace");
    REQUIRE(baas::baas_cli_parse({
        "BAAS_APP", "mcp", "--workspace", "/ws", "--transport", "http", "--host", "0.0.0.0"
    }).exit_code == 1, "mcp forbids 0.0.0.0");
    REQUIRE(baas::baas_cli_parse({
        "BAAS_APP", "mcp", "--workspace", "/ws", "--transport", "http", "--host", "192.168.1.50"
    }).exit_code == 1, "mcp forbids LAN IP");
    REQUIRE(baas::baas_cli_parse({
        "BAAS_APP", "mcp", "--workspace", "/ws", "--transport", "stdio", "--no-auth"
    }).exit_code == 1, "mcp stdio forbids --no-auth");
    REQUIRE(baas::baas_cli_parse({
        "BAAS_APP", "mcp", "--workspace", "/ws", "--transport", "http", "--parent-pid", "100", "--no-auth"
    }).exit_code == 1, "mcp forbids --no-auth with --parent-pid");
    REQUIRE(baas::baas_cli_parse({
        "BAAS_APP", "mcp", "--workspace", "/ws", "--transport", "http", "--require-auth", "--no-auth"
    }).exit_code == 1, "mcp forbids --require-auth with --no-auth");

    // ocr missing/unknown subcommand & unexpected positional
    REQUIRE(baas::baas_cli_parse({"BAAS_APP", "ocr"}).exit_code == 2, "bare ocr rejected");
    REQUIRE(baas::baas_cli_parse({"BAAS_APP", "ocr", "bad"}).exit_code == 2, "unknown ocr subcommand rejected");
    REQUIRE(baas::baas_cli_parse({"BAAS_APP", "info", "extra_pos"}).exit_code == 2, "unexpected positional rejected");
}

void test_zero_echo_secret_redaction()
{
    struct RedactCase {
        std::vector<std::string> args;
        std::string secret;
        std::string expected_substring;
        int expected_exit;
        std::string expected_cmd;
    };

    const std::vector<RedactCase> cases = {
        {{"BAAS_APP", "mcp", "--workspace", "/ws", "--token=MY_SECRET_123"}, "MY_SECRET_123", "Unsupported option: --token", 1, "mcp"},
        {{"BAAS_APP", "--mcp", "--workspace", "/ws", "--token=reject-this-placeholder"}, "reject-this-placeholder", "Unsupported option: --token", 1, "mcp"},
        {{"BAAS_APP", "fight", "--ipc-token=SECRET_IPC_999"}, "SECRET_IPC_999", "Unsupported option: --ipc-token", 2, "fight"},
        {{"BAAS_APP", "ocr", "serve", "--secret-key=VAL_XYZ_777"}, "VAL_XYZ_777", "Unsupported option: --secret-key", 2, "ocr.serve"},
        {{"BAAS_APP", "info", "-x=SHORT_SECRET_42"}, "SHORT_SECRET_42", "Unsupported option: -x", 2, "info"},
        // CLI-BUG-07: attached short options -t<SECRET>, -h<SECRET>, and UTF-8 -<cp><SECRET>
        {{"BAAS_APP", "info", "-tCANARY_9A8B7C"}, "CANARY_9A8B7C", "Unsupported option: -t", 2, "info"},
        {{"BAAS_APP", "info", "-hCANARY_XYZ"}, "CANARY_XYZ", "Unsupported option: -h", 2, "info"},
        {{"BAAS_APP", "mcp", "--workspace", "/ws", "-tCANARY_MCP"}, "CANARY_MCP", "Unsupported option: -t", 1, "mcp"},
        {{"BAAS_APP", "info", "-\xE6\xB5\x8B" "CANARY_UTF8"}, "CANARY_UTF8", "Unsupported option: -\xE6\xB5\x8B", 2, "info"},
        // CLI-BUG-03: --check=<val>, --mcp=<val>, --version=<val>, -V=<val>
        {{"BAAS_APP", "--check=CHECK_SECRET", "--server", "CN", "--language", "zh-cn", "--stdin"}, "CHECK_SECRET", "--check", 1, "check"},
        {{"BAAS_APP", "--mcp=MCP_SECRET", "--workspace", "/ws"}, "MCP_SECRET", "--mcp", 1, "mcp"},
        {{"BAAS_APP", "--version=VER_SECRET"}, "VER_SECRET", "--version", 2, "version"},
        {{"BAAS_APP", "-V=V_SECRET"}, "V_SECRET", "-V", 2, "version"},
        {{"BAAS_APP", "--help=ROOT_HELP_SECRET"}, "ROOT_HELP_SECRET", "--help", 2, ""},
        {{"BAAS_APP", "-h=ROOT_H_SECRET"}, "ROOT_H_SECRET", "--help", 2, ""},
        {{"BAAS_APP", "info", "--=EMPTY_LONG_SECRET"}, "EMPTY_LONG_SECRET", "Unsupported option: --", 2, "info"},
        {{"BAAS_APP", "info", "-=EMPTY_SHORT_SECRET"}, "EMPTY_SHORT_SECRET", "Unsupported option: -", 2, "info"},
        {{"BAAS_APP", "ocr", "serve", "--host="}, "=", "Missing value for --host", 2, "ocr.serve"},
        {{"BAAS_APP", "info", "--project-dir="}, "=", "Missing value for --project-dir", 2, "info"},
        {{"BAAS_APP", "info", "--json=FLAG_SECRET_88"}, "FLAG_SECRET_88", "--json", 2, "info"},
        {{"BAAS_APP", "fight", "--help=HELP_SECRET_55"}, "HELP_SECRET_55", "--help", 2, "fight"},
        {{"BAAS_APP", "ocr", "serve", "--port=PORT_SECRET_11"}, "PORT_SECRET_11", "--port", 2, "ocr.serve"},
        {{"BAAS_APP", "fight", "--log-mode=MODE_SECRET_22"}, "MODE_SECRET_22", "--log-mode", 2, "fight"}
    };

    for (const auto& c : cases) {
        const auto res = baas::baas_cli_parse(c.args);
        REQUIRE(!res.ok(), "Secret redaction case must fail");
        REQUIRE(res.exit_code == c.expected_exit,
                "Unexpected exit code in redaction case: " + res.error_message);
        if (!c.expected_cmd.empty()) {
            REQUIRE(res.command_id == c.expected_cmd,
                    "Unexpected command_id '" + res.command_id + "' (expected '" + c.expected_cmd + "')");
        }
        REQUIRE(baas::baas_cli_validate_utf8(res.error_message).ok,
                "Error message must always be valid UTF-8: " + res.error_message);
        REQUIRE(contains_text(res.error_message, c.expected_substring),
                "Expected substring '" + c.expected_substring + "' in '" + res.error_message + "'");
        REQUIRE(!contains_text(res.error_message, c.secret),
                "SECRET LEAKED in error message: " + res.error_message);
    }

    // Standalone check attached short option redaction (CLI-BUG-07)
    const auto chk_attached = baas::baas_parse_standalone_check_args({"baas_workflow_check", "-tCANARY_CHK"});
    REQUIRE(!chk_attached.ok() && chk_attached.exit_code == 1 &&
                    contains_text(chk_attached.error_message, "Unsupported option: -t") &&
                    !contains_text(chk_attached.error_message, "CANARY_CHK"),
            "Standalone check must redact attached short option payload");
}

void test_three_level_help_generation()
{
    // Level 1: Root help (no args, --help, -h)
    for (const std::vector<std::string>& args : std::vector<std::vector<std::string>>{
            {"BAAS_APP"}, {"BAAS_APP", "--help"}, {"BAAS_APP", "-h"}}) {
        const auto res = baas::baas_cli_parse(args);
        REQUIRE(res.is_help() && res.exit_code == 0, "Root help must succeed with exit 0");
        REQUIRE(contains_text(res.help_text, "Usage:"), "Root help must contain Usage:");
        for (const std::string_view leaf : baas::baas_cli_collect_leaf_command_paths()) {
            REQUIRE(contains_text(res.help_text, std::string(leaf)),
                    "Root help missing registered command: " + std::string(leaf));
        }
        std::ostringstream oss;
        baas::BAASCliHelpFormatter::write_help(oss, res.help_text);
        REQUIRE(oss.str() == res.help_text, "write_help must emit exact help_text");
    }

    // Level 2: Group help (`ocr --help`, `ocr -h`)
    for (const std::string& flag : {"--help", "-h"}) {
        const auto res = baas::baas_cli_parse({"BAAS_APP", "ocr", flag});
        REQUIRE(res.is_help() && res.exit_code == 0 && res.command_id == "ocr",
                "ocr group help must succeed with exit 0");
        REQUIRE(contains_text(res.help_text, "Usage: BAAS_APP ocr"), "ocr group usage mismatch");
        for (const auto& sub : baas::baas_ocr_group_command_spec().subcommands) {
            REQUIRE(contains_text(res.help_text, std::string(sub.name)),
                    "ocr group help missing subcommand: " + std::string(sub.name));
        }
    }

    // Level 3: Every registered leaf command
    const std::vector<std::pair<std::vector<std::string>, std::string>> leaf_cmds = {
        {{"BAAS_APP", "version", "--help"}, "version"},
        {{"BAAS_APP", "info", "--help"}, "info"},
        {{"BAAS_APP", "check", "--help"}, "check"},
        {{"BAAS_APP", "--check", "--help"}, "check"},
        {{"BAAS_APP", "fight", "--help"}, "fight"},
        {{"BAAS_APP", "ocr", "run", "--help"}, "ocr.run"},
        {{"BAAS_APP", "ocr", "test", "--help"}, "ocr.test"},
        {{"BAAS_APP", "ocr", "serve", "--help"}, "ocr.serve"},
        {{"BAAS_APP", "mcp", "--help"}, "mcp"},
        {{"BAAS_APP", "--mcp", "-h"}, "mcp"}
    };

    for (const auto& [args, expected_id] : leaf_cmds) {
        const auto res = baas::baas_cli_parse(args);
        REQUIRE(res.is_help() && res.exit_code == 0 && res.command_id == expected_id,
                "Leaf help failed for " + expected_id);
        const auto* spec = find_spec_by_id(expected_id);
        REQUIRE(spec != nullptr, "Spec must exist in registry: " + expected_id);
        for (const auto& opt : spec->options) {
            REQUIRE(contains_text(res.help_text, std::string(opt.long_name)),
                    "Leaf help for " + expected_id + " missing option " + std::string(opt.long_name));
        }
    }

    // CLI-BUG-17: multi-option headings present, 1-option sections dropped, single aligned column width
    const auto fight_help = baas::baas_cli_parse({"BAAS_APP", "fight", "--help"});
    REQUIRE(contains_text(fight_help.help_text, "Workflow Options:") &&
                    contains_text(fight_help.help_text, "Logging Options:") &&
                    contains_text(fight_help.help_text, "Control Channel Options:"),
            "fight --help must render multi-option group headings");
    REQUIRE(!contains_text(fight_help.help_text, "\nHelp:\n") &&
                    !contains_text(fight_help.help_text, "Project Options:") &&
                    !contains_text(fight_help.help_text, "Supervision Options:"),
            "fight --help must merge 1-option sections into Options:");

    // Verify all option description columns align to one single column offset on fight --help.
    std::istringstream iss(fight_help.help_text);
    std::string line;
    std::set<std::size_t> desc_columns;
    while (std::getline(iss, line)) {
        if (line.starts_with("  -")) {
            const std::size_t gap = line.find("  ", 2);
            REQUIRE(gap != std::string::npos, "Help option line missing column separator: " + line);
            const std::size_t desc_col = line.find_first_not_of(' ', gap);
            REQUIRE(desc_col != std::string::npos, "Help option line missing description: " + line);
            desc_columns.insert(desc_col);
        }
    }
    REQUIRE(desc_columns.size() == 1, "All option descriptions on one help screen must share one column width");
}

void test_legacy_shim_compatibility()
{
    // -V and --version
    {
        const auto v1 = baas::baas_cli_parse({"BAAS_APP", "-V"});
        REQUIRE(v1.ok() && v1.command_id == "version" && v1.legacy_invocation,
                "-V must normalize to legacy version");
        const auto v2 = baas::baas_cli_parse({"BAAS_APP", "--version", "--json"});
        REQUIRE(v2.ok() && v2.command_id == "version" && v2.legacy_invocation && v2.flag_value("--json"),
                "--version --json must normalize to legacy version");
        const auto v_bad = baas::baas_cli_parse({"BAAS_APP", "-V", "--bad"});
        REQUIRE(!v_bad.ok() && v_bad.exit_code == 2, "-V --bad must exit 2");
    }

    // Legacy --check (leading, trailing, and CLI-BUG-09 interleaved rejection)
    {
        const auto c1 = baas::baas_cli_parse({"BAAS_APP", "--check", "--server", "CN", "--language", "zh-cn", "--stdin"});
        const auto c2 = baas::baas_cli_parse({"BAAS_APP", "--server", "CN", "--language", "zh-cn", "--stdin", "--check"});
        REQUIRE(c1.ok() && c1.command_id == "check" && c1.legacy_invocation, "leading --check must succeed");
        REQUIRE(c2.ok() && c2.command_id == "check" && c2.legacy_invocation, "trailing --check must succeed");
        REQUIRE(c1.string_value("--server") == c2.string_value("--server") &&
                        c1.flag_value("--stdin") == c2.flag_value("--stdin"),
                "leading and trailing --check must bind identically");

        const auto c_missing = baas::baas_cli_parse({"BAAS_APP", "--server", "CN", "--check", "--language"});
        REQUIRE(!c_missing.ok() && c_missing.exit_code == 1, "legacy --check missing value must exit 1");

        // CLI-BUG-09: interleaved --server --check CN must NOT glue --server to CN.
        const auto c_interleaved = baas::baas_cli_parse({
            "BAAS_APP", "--server", "--check", "CN", "--language", "zh-cn", "--stdin"
        });
        REQUIRE(!c_interleaved.ok() && c_interleaved.command_id == "check" && c_interleaved.exit_code == 1,
                "Interleaved --server --check CN must be rejected with exit 1");

        // '--check' after '--' must be treated as a positional file name, not an exclusive mode conflict.
        const auto c_pos = baas::baas_cli_parse({
            "BAAS_APP", "--check", "--server", "CN", "--language", "zh-cn", "--", "--check"
        });
        REQUIRE(c_pos.ok() && c_pos.command_id == "check" && c_pos.legacy_invocation,
                "'--check' after '--' must succeed as positional");
        baas::BAASCheckOptions pos_opts;
        std::string bind_err;
        REQUIRE(baas::baas_bind_check_options(c_pos, pos_opts, bind_err) && pos_opts.workflow_file == "--check",
                "'--check' after '--' must bind as workflow_file");
    }

    // Legacy --mcp (leading, mid-args, and CLI-BUG-09 interleaved rejection)
    {
        const auto m1 = baas::baas_cli_parse({"BAAS_APP", "--mcp", "--workspace", "/ws", "--transport", "http", "--port", "0"});
        REQUIRE(m1.ok() && m1.command_id == "mcp" && m1.legacy_invocation,
                "leading --mcp must succeed");

        const auto m_missing = baas::baas_cli_parse({"BAAS_APP", "--transport", "stdio", "--mcp", "--workspace"});
        REQUIRE(!m_missing.ok() && m_missing.command_id == "mcp" && m_missing.exit_code == 1,
                "legacy --mcp missing value must exit 1");

        const auto m_interleaved = baas::baas_cli_parse({
            "BAAS_APP", "--workspace", "--mcp", "/ws", "--transport", "stdio"
        });
        REQUIRE(!m_interleaved.ok() && m_interleaved.command_id == "mcp" && m_interleaved.exit_code == 1,
                "Interleaved --workspace --mcp /ws must be rejected with exit 1");
    }

    // Exclusive mode conflicts (CLI-BUG-02: mcp conflicts MUST preserve command_id == "mcp")
    {
        const auto e1 = baas::baas_cli_parse({"BAAS_APP", "--mcp", "--check"});
        REQUIRE(!e1.ok() && e1.command_id == "mcp" && e1.exit_code == 1,
                "--mcp --check must exit 1 with command_id == mcp");
        const auto e2 = baas::baas_cli_parse({"BAAS_APP", "mcp", "--check"});
        REQUIRE(!e2.ok() && e2.command_id == "mcp" && e2.exit_code == 1,
                "mcp --check must exit 1 with command_id == mcp");
        const auto e3 = baas::baas_cli_parse({"BAAS_APP", "--check", "--mcp"});
        REQUIRE(!e3.ok() && e3.command_id == "mcp" && e3.exit_code == 1,
                "--check --mcp must exit 1 with command_id == mcp");
        const auto e4 = baas::baas_cli_parse({"BAAS_APP", "mcp", "--mcp"});
        REQUIRE(!e4.ok() && e4.command_id == "mcp" && e4.exit_code == 1,
                "mcp --mcp must exit 1 with command_id == mcp");
        const auto e5 = baas::baas_cli_parse({"BAAS_APP", "--check", "--check"});
        REQUIRE(!e5.ok() && e5.command_id == "check" && e5.exit_code == 1,
                "duplicate --check must exit 1");
        REQUIRE(baas::baas_cli_parse({"BAAS_APP", "fight", "--mcp"}).exit_code == 2,
                "fight --mcp must exit 2");
        REQUIRE(baas::baas_cli_parse({"BAAS_APP", "info", "--project-dir", "check", "--bad"}).exit_code == 2,
                "info --project-dir check --bad must treat check as value and exit 2");
    }

    // Implicit legacy fight
    {
        const auto f_ok = baas::baas_cli_parse({"BAAS_APP", "--workflow-file", "axis.json", "--skip-enter-fight"});
        REQUIRE(f_ok.ok() && f_ok.command_id == "fight" && f_ok.legacy_invocation &&
                        f_ok.flag_value("--skip-enter-fight"),
                "implicit fight options must normalize cleanly");
        const auto f_bad_pid = baas::baas_cli_parse({"BAAS_APP", "--parent-pid", "0"});
        REQUIRE(!f_bad_pid.ok() && f_bad_pid.exit_code == 2 && f_bad_pid.legacy_invocation,
                "implicit fight --parent-pid 0 must exit 2");
        const auto unknown_cmd = baas::baas_cli_parse({"BAAS_APP", "bad"});
        REQUIRE(!unknown_cmd.ok() && unknown_cmd.exit_code == 2, "unknown command 'bad' must exit 2");
    }
}

void test_utf8_and_utf16_argument_collection()
{
    // Valid ASCII, CJK, and 4-byte Emoji roundtrip
    const std::vector<std::string> valid_utf8 = {"BAAS_APP", "info", "--project-dir", "测试🚀/轴校验_国際服_테스트"};
    const auto col8 = baas::baas_collect_utf8_args_from_utf8(valid_utf8);
    REQUIRE(col8.ok && col8.args == valid_utf8, "Valid UTF-8 ASCII/CJK/Emoji args must succeed");

    // Valid UTF-16LE including surrogate pair U+1F680 (D83D DE80)
    const std::u16string emoji_u16 = {
        u'\u6D4B', u'\u8BD5', static_cast<char16_t>(0xD83D), static_cast<char16_t>(0xDE80)
    };
    const auto col16 = baas::baas_collect_utf8_args_from_utf16({u"BAAS_APP", u"info", u"--project-dir", emoji_u16});
    REQUIRE(col16.ok && col16.args.size() == 4 && col16.args[3] == "测试🚀",
            "UTF-16LE CJK + surrogate-pair Emoji must transcode to exact UTF-8");

    // Exact error_offset and error_code assertions for UTF-8 and UTF-16 validation
    {
        const auto v_trunc = baas::baas_cli_validate_utf8("abc\xE6\xB5");
        REQUIRE(!v_trunc.ok && v_trunc.error_offset == 3 && v_trunc.error_code == "TOO_SHORT",
                "Truncated UTF-8 must report TOO_SHORT at offset 3");
        const auto v_overlong = baas::baas_cli_validate_utf8("x\xC0\xAFy");
        REQUIRE(!v_overlong.ok && v_overlong.error_offset == 1 && v_overlong.error_code == "OVERLONG",
                "Overlong UTF-8 must report OVERLONG at offset 1");
        const auto v_surr = baas::baas_cli_validate_utf8("xy\xED\xA0\x80z");
        REQUIRE(!v_surr.ok && v_surr.error_offset == 2 && v_surr.error_code == "SURROGATE",
                "Surrogate UTF-8 must report SURROGATE at offset 2");
        const auto v_large = baas::baas_cli_validate_utf8("\xF4\x90\x80\x80");
        REQUIRE(!v_large.ok && v_large.error_offset == 0 && v_large.error_code == "TOO_LARGE",
                "Out-of-range UTF-8 must report TOO_LARGE at offset 0");

        // CLI-BUG-08: Embedded NUL rejection across validation, path conversion, and arg collection
        const std::string with_nul("abc\0def", 7);
        const auto v_nul = baas::baas_cli_validate_utf8(with_nul);
        REQUIRE(!v_nul.ok && v_nul.error_offset == 3 && v_nul.error_code == "EMBEDDED_NUL",
                "Embedded NUL byte must be rejected at offset 3");
        std::filesystem::path nul_path = "sentinel";
        REQUIRE(!baas::baas_cli_try_utf8_to_path(with_nul, nul_path) && nul_path.empty(),
                "baas_cli_try_utf8_to_path must reject embedded NUL and clear out");
        const auto parse_nul = baas::baas_cli_parse({"BAAS_APP", "info", "--project-dir", with_nul});
        REQUIRE(!parse_nul.ok() && parse_nul.exit_code == 2, "baas_cli_parse must reject embedded NUL");

        const std::u16string u16_nul(u"ab\0cd", 5);
        std::string u16_out = "sentinel";
        const auto u16_nul_res = baas::baas_cli_utf16_to_utf8(u16_nul, u16_out);
        REQUIRE(!u16_nul_res.ok && u16_nul_res.error_offset == 2 &&
                        u16_nul_res.error_code == "EMBEDDED_NUL" && u16_out.empty(),
                "Embedded UTF-16 NUL must be rejected");

        // CLI-BUG-11: Unicode Table 3-7 maximal valid subpart substitution
        REQUIRE(baas::baas_cli_sanitize_utf8("\xE6\xB5") == "\xEF\xBF\xBD",
                "Truncated 3-byte prefix must emit exactly 1 U+FFFD");
        REQUIRE(baas::baas_cli_sanitize_utf8("\xF0\x9F\x9A") == "\xEF\xBF\xBD",
                "Truncated 4-byte prefix must emit exactly 1 U+FFFD");
        REQUIRE(baas::baas_cli_sanitize_utf8("\xE0\x80\xAF") == "\xEF\xBF\xBD\xEF\xBF\xBD\xEF\xBF\xBD",
                "Invalid overlong prefix must emit 3 U+FFFD per Table 3-7");

        std::string out = "sentinel";
        const std::u16string u16_high_in = {u'a', static_cast<char16_t>(0xD83D)};
        const auto u16_high = baas::baas_cli_utf16_to_utf8(u16_high_in, out);
        REQUIRE(!u16_high.ok && u16_high.error_offset == 1 && u16_high.error_code == "SURROGATE" && out.empty(),
                "Lone high UTF-16 surrogate must report SURROGATE at offset 1 and clear out");
        out = "sentinel";
        const std::u16string u16_low_in = {static_cast<char16_t>(0xDC00), u'z'};
        const auto u16_low = baas::baas_cli_utf16_to_utf8(u16_low_in, out);
        REQUIRE(!u16_low.ok && u16_low.error_offset == 0 && u16_low.error_code == "SURROGATE" && out.empty(),
                "Lone low UTF-16 surrogate must report SURROGATE at offset 0 and clear out");
    }

    // CLI-BUG-01: Invalid UTF-8/UTF-16 args preserve check/mcp command context & exit_code=1
    {
        const std::string bad_arg("bad\xFF.json");
        const auto chk_bad = baas::baas_cli_parse({
            "BAAS_APP", "check", "--server", "CN", "--language", "zh-cn", bad_arg
        });
        REQUIRE(!chk_bad.ok() && chk_bad.command_id == "check" && chk_bad.exit_code == 1,
                "check with invalid UTF-8 arg must exit 1 with command_id == check");

        const auto legacy_chk_bad = baas::baas_cli_parse({
            "BAAS_APP", "--server", "CN", "--language", "zh-cn", bad_arg, "--check"
        });
        REQUIRE(!legacy_chk_bad.ok() && legacy_chk_bad.command_id == "check" && legacy_chk_bad.exit_code == 1,
                "legacy --check with invalid UTF-8 arg must exit 1 with command_id == check");

        const auto mcp_bad = baas::baas_cli_parse({"BAAS_APP", "mcp", "--workspace", bad_arg});
        REQUIRE(!mcp_bad.ok() && mcp_bad.command_id == "mcp" && mcp_bad.exit_code == 1,
                "mcp with invalid UTF-8 arg must exit 1 with command_id == mcp");

        const auto legacy_mcp_bad = baas::baas_cli_parse({"BAAS_APP", "--mcp", "--workspace", bad_arg});
        REQUIRE(!legacy_mcp_bad.ok() && legacy_mcp_bad.command_id == "mcp" && legacy_mcp_bad.exit_code == 1,
                "legacy --mcp with invalid UTF-8 arg must exit 1 with command_id == mcp");

        const std::u16string lone_high = {static_cast<char16_t>(0xD83D), u'x'};
        const auto u16_chk = baas::baas_collect_utf8_args_from_utf16({
            u"BAAS_APP", u"check", u"--server", u"CN", u"--language", u"zh-cn", lone_high
        });
        REQUIRE(!u16_chk.ok && u16_chk.failed_command_hint == "check",
                "UTF-16 failure on check must hint command_id == check");

        const auto u16_mcp = baas::baas_collect_utf8_args_from_utf16({
            u"BAAS_APP", u"mcp", u"--workspace", lone_high
        });
        REQUIRE(!u16_mcp.ok && u16_mcp.failed_command_hint == "mcp",
                "UTF-16 failure on mcp must hint command_id == mcp");
    }

    // Invalid UTF-8 sequences rejected cleanly without raw byte echo
    const std::vector<std::string> bad_utf8_samples = {
        std::string("bad\xFF\xFE"),
        std::string("abc\xE6\xB5"),
        std::string("x\xC0\xAFy"),
        std::string("x\xED\xA0\x80y"),
        std::string("\xF4\x90\x80\x80")
    };
    for (const std::string& bad : bad_utf8_samples) {
        const auto res = baas::baas_collect_utf8_args_from_utf8({"BAAS_APP", bad});
        REQUIRE(!res.ok && res.args.empty() && res.failed_arg_index == 1,
                "Invalid UTF-8 argument must be rejected");
        REQUIRE(baas::baas_cli_validate_utf8(res.error_message).ok,
                "Error message itself must be valid UTF-8 (no raw invalid byte echo)");

        const auto parsed = baas::baas_cli_parse({"BAAS_APP", "info", "--project-dir", bad});
        REQUIRE(!parsed.ok() && parsed.exit_code == 2 && baas::baas_cli_validate_utf8(parsed.error_message).ok,
                "baas_cli_parse must reject invalid UTF-8 without exception or raw byte echo");
    }

    // Lone UTF-16 surrogates rejected cleanly
    const std::u16string lone_high = {u'a', static_cast<char16_t>(0xD83D)};
    const auto res_high = baas::baas_collect_utf8_args_from_utf16({u"BAAS_APP", lone_high});
    REQUIRE(!res_high.ok && res_high.failed_arg_index == 1 && contains_text(res_high.error_message, "SURROGATE"),
            "Lone UTF-16 high surrogate must be rejected with SURROGATE");

    const std::u16string lone_low = {static_cast<char16_t>(0xDC00), u'z'};
    const auto res_low = baas::baas_collect_utf8_args_from_utf16({u"BAAS_APP", lone_low});
    REQUIRE(!res_low.ok && contains_text(res_low.error_message, "SURROGATE"),
            "Lone UTF-16 low surrogate must be rejected with SURROGATE");

    const std::u16string reversed = {static_cast<char16_t>(0xDC00), static_cast<char16_t>(0xD800)};
    const auto res_rev = baas::baas_collect_utf8_args_from_utf16({u"BAAS_APP", reversed});
    REQUIRE(!res_rev.ok && contains_text(res_rev.error_message, "SURROGATE"),
            "Reversed UTF-16 surrogate pair must be rejected");

    // Path conversion roundtrip on real Unicode directory
    ScopedTempDir tmp("baas_cli_utf8");
    std::filesystem::path unicode_rel;
    REQUIRE(baas::baas_cli_try_utf8_to_path("测试🚀", unicode_rel), "try_utf8_to_path must succeed on CJK+Emoji");
    const std::filesystem::path sub = tmp.path() / unicode_rel;
    std::filesystem::create_directories(sub);
    REQUIRE(std::filesystem::is_directory(sub), "Unicode directory must exist");
    const std::string back = baas::baas_cli_path_to_utf8(sub);
    REQUIRE(baas::baas_cli_validate_utf8(back).ok && contains_text(back, "测试🚀"),
            "path_to_utf8 must preserve CJK + Emoji");
}

void test_standalone_check_parity()
{
    const auto standalone = baas::baas_parse_standalone_check_args({
        "baas_workflow_check", "--server", "Global", "--language", "zh-tw",
        "--error-mode", "first", "轴校验_国際服_테스트.json"
    });
    const auto via_app = baas::baas_cli_parse({
        "BAAS_APP", "check", "--server", "Global", "--language", "zh-tw",
        "--error-mode", "first", "轴校验_国際服_테스트.json"
    });
    REQUIRE(standalone.ok() && via_app.ok(), "Both standalone and app check must succeed");

    baas::BAASCheckOptions s_opts;
    baas::BAASCheckOptions a_opts;
    std::string err;
    REQUIRE(baas::baas_bind_check_options(standalone, s_opts, err) &&
                    baas::baas_bind_check_options(via_app, a_opts, err),
            "Binding standalone and app check options must succeed");
    REQUIRE(s_opts.server == a_opts.server && s_opts.language == a_opts.language &&
                    s_opts.error_mode == a_opts.error_mode && s_opts.use_stdin == a_opts.use_stdin &&
                    s_opts.workflow_file == a_opts.workflow_file,
            "Standalone baas_workflow_check and BAAS_APP check options must match 100%");

    const auto with_flag = baas::baas_parse_standalone_check_args({
        "baas_workflow_check", "--check", "--server", "CN", "--language", "zh-cn", "--stdin"
    });
    REQUIRE(with_flag.ok() && with_flag.flag_value("--stdin"), "Standalone check must tolerate single --check");

    // CLI-BUG-10: duplicate --check rejected in standalone parity with BAAS_APP
    const auto dup_check = baas::baas_parse_standalone_check_args({
        "baas_workflow_check", "--check", "--check", "--server", "CN", "--language", "zh-cn", "--stdin"
    });
    REQUIRE(!dup_check.ok() && dup_check.exit_code == 1,
            "Standalone check must reject duplicate --check");

    // CLI-BUG-03: --check=<val> rejected in standalone with zero echo
    const auto eq_check = baas::baas_parse_standalone_check_args({
        "baas_workflow_check", "--check=SECRET_VAL", "--server", "CN", "--language", "zh-cn", "--stdin"
    });
    REQUIRE(!eq_check.ok() && eq_check.exit_code == 1 && !contains_text(eq_check.error_message, "SECRET_VAL"),
            "Standalone check must reject --check=<val> without echoing value");

    // CLI-BUG-09: interleaved --server --check CN rejected in standalone
    const auto interleaved = baas::baas_parse_standalone_check_args({
        "baas_workflow_check", "--server", "--check", "CN", "--language", "zh-cn", "--stdin"
    });
    REQUIRE(!interleaved.ok() && interleaved.exit_code == 1,
            "Standalone check must reject interleaved --server --check CN");

    // CLI-BUG-15: empty positional rejected in standalone
    const auto empty_pos = baas::baas_parse_standalone_check_args({
        "baas_workflow_check", "--server", "CN", "--language", "zh-cn", ""
    });
    REQUIRE(!empty_pos.ok() && empty_pos.exit_code == 1,
            "Standalone check must reject empty positional");

    const auto help = baas::baas_parse_standalone_check_args({"baas_workflow_check", "--help"});
    REQUIRE(help.is_help() && help.exit_code == 0 && contains_text(help.help_text, "Usage: baas_workflow_check"),
            "Standalone check --help must format with baas_workflow_check program name");

    const auto unknown = baas::baas_parse_standalone_check_args({"baas_workflow_check", "--unknown-flag"});
    REQUIRE(!unknown.ok() && unknown.exit_code == 1, "Standalone unknown flag must exit 1");
}

void test_info_and_version_payloads()
{
    // Version command output checks (manual RFC 8259 JSON formatting + escaping)
    {
        baas::BAASVersionIdentity id{
            .version = "1.2.3-test",
            .commit = "abcdef123456",
            .platform = "windows-x86_64",
            .ort_package_version = "1.22.1-slim1"
        };
        baas::BAASVersionOptions plain_opts;
        REQUIRE(baas::baas_format_version_output(plain_opts, id) == "1.2.3-test\n", "Plain version output mismatch");

        baas::BAASVersionOptions json_opts;
        json_opts.output.json = true;
        std::ostringstream oss;
        REQUIRE(baas::baas_run_version_command(json_opts, oss, id) == 0, "run_version_command must return 0");
        const auto parsed = nlohmann::json::parse(oss.str());
        REQUIRE(parsed.at("schema_version") == 1 && parsed.at("version") == "1.2.3-test" &&
                        parsed.at("release_version") == "v1.2.3-test" && parsed.at("commit") == "abcdef123456" &&
                        parsed.at("platform") == "windows-x86_64" && parsed.at("ort_package_version") == "1.22.1-slim1",
                "Version JSON payload mismatch");

        // Verify RFC 8259 escaping of quotes, backslashes, and control characters.
        baas::BAASVersionIdentity esc_id{
            .version = "1.0\"a\\b\n",
            .commit = "c\t\x01",
            .platform = "p",
            .ort_package_version = "o"
        };
        const auto esc_parsed = nlohmann::json::parse(baas::baas_format_version_output(json_opts, esc_id));
        REQUIRE(esc_parsed.at("version") == esc_id.version && esc_parsed.at("commit") == esc_id.commit,
                "Version manual JSON escaper must roundtrip special characters");
    }

    // Info command payload: capabilities, out-of-line feature probes, deduplicated stats, CLI-BUG-13
    {
        ScopedTempDir tmp("baas_cli_info");
        const std::filesystem::path resource_dir = tmp.path() / "resource";
        const std::filesystem::path ocr_dir = resource_dir / "ocr_models";
        const std::filesystem::path yolo_dir = resource_dir / "yolo_models";
        std::filesystem::create_directories(ocr_dir);
        std::filesystem::create_directories(yolo_dir);

        {
            std::ofstream out(resource_dir / "static.json", std::ios::binary);
            out << R"({
                "ocr_model_name": {
                    "en-us": {"det": "det.onnx", "rec": "en_rec.onnx", "dict": "en_dict.txt"},
                    "ja-jp": {"det": "det.onnx", "rec": "ja_rec.onnx", "dict": "ja_dict.txt"}
                }
            })";
        }
        {
            std::ofstream(ocr_dir / "det.onnx", std::ios::binary) << "d";
            std::ofstream(ocr_dir / "en_rec.onnx", std::ios::binary) << "r";
            std::ofstream(ocr_dir / "en_dict.txt", std::ios::binary) << "k";
            std::ofstream(yolo_dir / "best.onnx", std::ios::binary) << "y";
        }

        baas::BAASInfoOptions opts;
        opts.output.json = true;
        opts.project.project_dir = baas::baas_cli_path_to_utf8(tmp.path());

        baas::BAASInfoRuntimeContext ctx = baas::baas_default_info_context();
        ctx.ort_version = "1.22.1";
        ctx.resource_identity = std::string(64, 'a');

        const auto report = baas::baas_build_info_json(opts, ctx);
        REQUIRE(report.at("schema_version") == 1 && report.at("protocol_version") == 1, "info versions mismatch");
        REQUIRE(report.at("ort_version") == "1.22.1" && report.at("resource_identity") == std::string(64, 'a'),
                "info injected runtime identity mismatch");
        REQUIRE(report.at("assets").at("yolo_models_present") == true, "yolo_models_present must be true");
        REQUIRE(report.at("ocr_languages").size() == 1 && report.at("ocr_languages")[0] == "en-us",
                "Only fully installed OCR languages must be reported");
        REQUIRE(report.at("compiled_features").at("scrcpy") == baas::baas_compiled_feature_scrcpy() &&
                        report.at("compiled_features").at("cuda") == baas::baas_compiled_feature_cuda(),
                "compiled_features must match out-of-line feature probes");

        const auto& caps = report.at("capabilities");
        auto has_cap = [&](const std::string& cap) {
            return std::any_of(caps.begin(), caps.end(), [&](const nlohmann::json& item) {
                return item.is_string() && item.get<std::string>() == cap;
            });
        };
        for (const std::string& required_cap : {
                "fight.contract_a.v1", "fight.remote_ocr.v1", "mcp.v1",
                "ocr.serve.v1", "ocr.http.v1", "ocr.health.v1",
                "ocr.shm.v1", "ocr.priority.v1", "ocr.auth_token.v1",
                "log.jsonl.v1", "host.control_rpc.v1"}) {
            REQUIRE(has_cap(required_cap), "info capabilities missing: " + required_cap);
        }

        // CLI-BUG-13: invalid UTF-8 project_dir must NOT fall back to install dir / CWD.
        baas::BAASInfoOptions bad_utf8_opts;
        bad_utf8_opts.output.json = true;
        bad_utf8_opts.project.project_dir = std::string("bad\xFF/dir");
        const auto bad_utf8_report = baas::baas_build_info_json(bad_utf8_opts, ctx);
        REQUIRE(bad_utf8_report.at("project_dir") == "" &&
                        bad_utf8_report.at("assets").at("yolo_models_present") == false &&
                        bad_utf8_report.at("ocr_languages").empty(),
                "Invalid UTF-8 project_dir must return empty project/assets without fallback");

        // Verify scrcpy is NOT hardcoded to true when unavailable
        ctx.has_scrcpy = false;
        const auto no_scrcpy = baas::baas_build_info_json(opts, ctx);
        REQUIRE(no_scrcpy.at("compiled_features").at("scrcpy") == false,
                "compiled_features.scrcpy must reflect false when scrcpy is unavailable");

        // Verify empty Unicode directory creates zero files and reports empty assets
        std::filesystem::path unicode_rel;
        REQUIRE(baas::baas_cli_try_utf8_to_path("测试🚀", unicode_rel), "Unicode rel path must succeed");
        const std::filesystem::path empty_dir = tmp.path() / unicode_rel;
        std::filesystem::create_directories(empty_dir);
        baas::BAASInfoOptions empty_opts;
        empty_opts.output.json = true;
        empty_opts.project.project_dir = baas::baas_cli_path_to_utf8(empty_dir);
        const auto empty_report = baas::baas_build_info_json(empty_opts, ctx);
        REQUIRE(empty_report.at("assets").at("yolo_models_present") == false &&
                        empty_report.at("ocr_languages").empty(),
                "Empty project dir must report missing assets and no OCR languages");
        REQUIRE(std::filesystem::is_empty(empty_dir), "info command must create zero files in project dir");

        // Verify malformed static.json ("det": null, "rec": 123, or broken syntax) never throws
        ScopedTempDir bad_tmp("baas_cli_info_bad_static");
        const std::filesystem::path bad_res = bad_tmp.path() / "resource";
        std::filesystem::create_directories(bad_res);
        {
            std::ofstream out(bad_res / "static.json", std::ios::binary);
            out << R"({
                "ocr_model_name": {
                    "en-us": {"det": null, "rec": 123, "dict": true},
                    "zh-cn": {"det": 42, "rec": null, "dict": "x.txt"},
                    "ja-jp": "not-an-object"
                }
            })";
        }
        baas::BAASInfoOptions bad_opts;
        bad_opts.output.json = true;
        bad_opts.project.project_dir = baas::baas_cli_path_to_utf8(bad_tmp.path());
        const auto bad_report = baas::baas_build_info_json(bad_opts, ctx);
        REQUIRE(bad_report.at("ocr_languages").empty(),
                "Malformed static.json types must not throw and must not report invalid languages");

        {
            std::ofstream out(bad_res / "static.json", std::ios::binary);
            out << "{broken json";
        }
        const auto broken_report = baas::baas_build_info_json(bad_opts, ctx);
        REQUIRE(broken_report.at("ocr_languages").empty(),
                "Broken static.json syntax must not throw");
    }
}

} // namespace

int main(int argc, char** argv)
{
    try {
        const auto os_args = baas::baas_collect_utf8_args(argc, argv);
        REQUIRE(os_args.ok && !os_args.args.empty(), "baas_collect_utf8_args must collect current process argv");
        test_lexing_and_double_dash_edge_cases();
        test_all_commands_and_option_groups();
        test_numeric_boundaries_enums_and_constraints();
        test_zero_echo_secret_redaction();
        test_three_level_help_generation();
        test_legacy_shim_compatibility();
        test_utf8_and_utf16_argument_collection();
        test_standalone_check_parity();
        test_info_and_version_payloads();
        std::cout << "BAASCliCoreTest PASSED all checks.\n";
        return 0;
    } catch (const std::exception& ex) {
        std::cerr << "BAASCliCoreTest FAILED: " << ex.what() << '\n';
        return 1;
    }
}
