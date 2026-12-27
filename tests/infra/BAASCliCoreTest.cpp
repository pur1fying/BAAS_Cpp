// Verify Win32 <wingdi.h> ERROR macro safety on all public CLI headers.
#define ERROR 0

#include "cli/BAASCheckCommand.h"
#include "cli/BAASCliCommandSpec.h"
#include "cli/BAASCliCore.h"
#include "cli/BAASCliHelpFormatter.h"
#include "cli/BAASCliLegacyShim.h"
#include "cli/BAASCliLexer.h"
#include "cli/BAASCliRegistry.h"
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
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <random>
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

bool contains_text(
        const std::string& haystack,
        const std::string& needle
)
{
    return haystack.find(needle) != std::string::npos;
}

void test_lexer_tokens_and_edge_cases()
{
    const std::vector<std::string> args = {
        "BAAS_APP",
        "--candidates=a=b=c",
        "--gpu-id",
        "-1",
        "-h",
        "-x=SECRET_SHORT",
        "-",
        "--",
        "--help",
        "-V",
        "-42"
    };

    baas::BAASCliLexer lexer(args, 1);

    const auto t0 = lexer.next();
    REQUIRE(t0.kind == baas::BAASCliTokenKind::LONG_OPTION, "Expected LONG_OPTION for --candidates=a=b=c");
    REQUIRE(t0.name == "--candidates" && t0.has_inline_value && t0.inline_value == "a=b=c",
            "Inline '=' must split strictly on the first '='");
    std::string_view v0;
    REQUIRE(lexer.take_value(t0, v0) && v0 == "a=b=c", "take_value must return inline value");

    const auto t1 = lexer.next();
    REQUIRE(t1.kind == baas::BAASCliTokenKind::LONG_OPTION && t1.name == "--gpu-id" && !t1.has_inline_value,
            "Expected --gpu-id option");
    std::string_view v1;
    REQUIRE(lexer.take_value(t1, v1) && v1 == "-1", "Negative integer must be accepted as option value");

    const auto t2 = lexer.next();
    REQUIRE(t2.kind == baas::BAASCliTokenKind::SHORT_OPTION && t2.name == "-h" && !t2.has_inline_value,
            "Expected short flag -h");

    const auto t3 = lexer.next();
    REQUIRE(t3.kind == baas::BAASCliTokenKind::SHORT_OPTION && t3.name == "-x" &&
                    t3.has_inline_value && t3.inline_value == "SECRET_SHORT",
            "Unknown short option with '=' must split name from secret value");

    const auto t4 = lexer.next();
    REQUIRE(t4.kind == baas::BAASCliTokenKind::POSITIONAL && t4.name == "-",
            "Bare '-' must be classified as POSITIONAL");

    const auto t5 = lexer.next();
    REQUIRE(t5.kind == baas::BAASCliTokenKind::POSITIONAL && t5.after_double_dash && t5.name == "--help",
            "Token after '--' must be POSITIONAL even if named '--help'");

    const auto t6 = lexer.next();
    REQUIRE(t6.kind == baas::BAASCliTokenKind::POSITIONAL && t6.after_double_dash && t6.name == "-V",
            "Token after '--' must be POSITIONAL even if named '-V'");

    const auto t7 = lexer.next();
    REQUIRE(t7.kind == baas::BAASCliTokenKind::POSITIONAL && t7.after_double_dash && t7.name == "-42",
            "Token after '--' must keep negative number literal");

    const auto end = lexer.next();
    REQUIRE(end.kind == baas::BAASCliTokenKind::END, "Lexer must emit END after final token");

    // Negative integer standalone is POSITIONAL, not SHORT_OPTION.
    const std::vector<std::string> neg_args = {"prog", "-123"};
    baas::BAASCliLexer neg_lexer(neg_args, 1);
    const auto neg_tok = neg_lexer.next();
    REQUIRE(neg_tok.kind == baas::BAASCliTokenKind::POSITIONAL && neg_tok.name == "-123",
            "Negative integer must not be classified as SHORT_OPTION");

    // Missing value when next token starts with "--".
    const std::vector<std::string> missing_args = {"prog", "--host", "--port", "8080"};
    baas::BAASCliLexer missing_lexer(missing_args, 1);
    const auto host_tok = missing_lexer.next();
    std::string_view missing_val;
    REQUIRE(!missing_lexer.take_value(host_tok, missing_val),
            "take_value must refuse to consume a subsequent '--' option as value");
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

    // 4. fight (Win32 control handles + logging + supervision + workflow + OCR client)
    {
        const auto res = baas::baas_cli_parse({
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
            "--log-level", "debug",
            "--control-in-handle", "120",
            "--control-out-handle", "124"
        });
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
        REQUIRE(opts.control.has_control_in_handle && opts.control.control_in_handle == 120 &&
                        opts.control.control_out_handle == 124 &&
                        opts.control.control_mode == "inherited_handles",
                "fight control handles must auto-select inherited_handles mode");
    }

    // 5. fight with POSIX control fds
    {
        const auto res = baas::baas_cli_parse({
            "BAAS_APP", "fight",
            "--control-in-fd", "3",
            "--control-out-fd=4",
            "--control-mode", "inherited_handles"
        });
        REQUIRE(res.ok(), "fight POSIX control fds must parse");
        baas::BAASFightOptions opts;
        REQUIRE(baas::baas_bind_fight_options(res, opts, err), "fight POSIX bind failed");
        REQUIRE(opts.control.has_control_in_fd && opts.control.control_in_fd == 3 &&
                        opts.control.control_out_fd == 4 &&
                        opts.control.control_mode == "inherited_handles",
                "fight POSIX control fds mismatch");
    }

    // 6. ocr run (local with negative --gpu-id -1 and remote)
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

    // 7. ocr test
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

    // 8. ocr serve
    {
        const auto res = baas::baas_cli_parse({
            "BAAS_APP", "ocr", "serve",
            "--host", "127.0.0.1",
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
        REQUIRE(res.ok() && res.command_id == "ocr.serve", "ocr serve must parse: " + res.error_message);
        baas::BAASOcrServeOptions opts;
        REQUIRE(baas::baas_bind_ocr_serve_options(res, opts, err), "ocr serve bind failed");
        REQUIRE(opts.host == "127.0.0.1" && opts.port == 0 && opts.max_queue == 64 &&
                        opts.runtime_file == "ocr.runtime.json" && opts.supervision.parent_pid == 999 &&
                        opts.logging.log_mode == "file" && opts.logging.log_format == "json" &&
                        opts.logging.log_dir == "/var/log/baas" && opts.logging.log_level == "warn" &&
                        opts.control.control_mode == "guarded_stdio",
                "ocr serve fields mismatch");
    }

    // 9. mcp (stdio & loopback http variants)
    {
        const auto stdio_res = baas::baas_cli_parse({
            "BAAS_APP", "mcp", "--workspace", "/ws", "--transport", "stdio",
            "--log-level", "trace", "--control-in-fd", "5", "--control-out-fd", "6"
        });
        REQUIRE(stdio_res.ok() && stdio_res.command_id == "mcp", "mcp stdio must parse");
        baas::BAASMcpOptions opts;
        REQUIRE(baas::baas_bind_mcp_options(stdio_res, opts, err), "mcp stdio bind failed");
        REQUIRE(opts.workspace == "/ws" && opts.transport == "stdio" &&
                        opts.logging.log_level == "trace" && opts.control.control_mode == "inherited_handles",
                "mcp stdio options mismatch");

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
    // from_chars boundaries & overflow checks
    REQUIRE(baas::baas_cli_parse({"BAAS_APP", "fight", "--parent-pid", "1"}).ok(), "parent-pid min=1");
    REQUIRE(baas::baas_cli_parse({"BAAS_APP", "fight", "--parent-pid", "2147483647"}).ok(), "parent-pid max");
    for (const std::string& bad : {"0", "-1", "2147483648", "99999999999999999999", "12abc", "abc"}) {
        const auto r = baas::baas_cli_parse({"BAAS_APP", "fight", "--parent-pid", bad});
        REQUIRE(!r.ok() && r.exit_code == 2, "parent-pid must reject " + bad);
    }

    REQUIRE(baas::baas_cli_parse({"BAAS_APP", "ocr", "test", "--gpu-id", "-1"}).ok(), "gpu-id min=-1");
    REQUIRE(baas::baas_cli_parse({"BAAS_APP", "ocr", "test", "--gpu-id", "65535"}).ok(), "gpu-id max=65535");
    for (const std::string& bad : {"-2", "65536", "1.5"}) {
        const auto r = baas::baas_cli_parse({"BAAS_APP", "ocr", "test", "--gpu-id", bad});
        REQUIRE(!r.ok() && r.exit_code == 2, "gpu-id must reject " + bad);
    }

    REQUIRE(baas::baas_cli_parse({"BAAS_APP", "ocr", "serve", "--port", "0", "--max-queue", "2"}).ok(), "serve min bounds");
    REQUIRE(baas::baas_cli_parse({"BAAS_APP", "ocr", "serve", "--port", "65535", "--max-queue", "64"}).ok(), "serve max bounds");
    REQUIRE(!baas::baas_cli_parse({"BAAS_APP", "ocr", "serve", "--port", "-1"}).ok(), "negative port rejected");
    REQUIRE(!baas::baas_cli_parse({"BAAS_APP", "ocr", "serve", "--port", "65536"}).ok(), "port > 65535 rejected");
    REQUIRE(!baas::baas_cli_parse({"BAAS_APP", "ocr", "serve", "--max-queue", "1"}).ok(), "max-queue < 2 rejected");
    REQUIRE(!baas::baas_cli_parse({"BAAS_APP", "ocr", "serve", "--max-queue", "65"}).ok(), "max-queue > 64 rejected");

    // uint64 handle bounds & overflow
    const std::string u64_max = std::to_string((std::numeric_limits<std::uint64_t>::max)());
    REQUIRE(baas::baas_cli_parse({
        "BAAS_APP", "fight", "--control-in-handle", "1", "--control-out-handle", u64_max
    }).ok(), "uint64 handle max must pass");
    for (const std::string& bad : {"0", "-1", "18446744073709551616", "0x10"}) {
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

    // Direct baas_bind_control_handle_options defensive rejection on half-pairs & mixed handles/fds
    {
        baas::BAASControlHandleOptions ctrl;
        std::string ctrl_err;

        baas::BAASCliParseResult half_handle;
        half_handle.values["--control-in-handle"] = {"10", 0, 10, false, baas::BAASCliOptionKind::UINT64};
        REQUIRE(!baas::baas_bind_control_handle_options(half_handle, ctrl, ctrl_err) && !ctrl_err.empty(),
                "Direct binder must reject half Win32 handle pair");

        baas::BAASCliParseResult half_fd;
        half_fd.values["--control-out-fd"] = {"4", 4, 0, false, baas::BAASCliOptionKind::INT64};
        ctrl_err.clear();
        REQUIRE(!baas::baas_bind_control_handle_options(half_fd, ctrl, ctrl_err) && !ctrl_err.empty(),
                "Direct binder must reject half POSIX fd pair");

        baas::BAASCliParseResult mixed;
        mixed.values["--control-in-handle"] = {"10", 0, 10, false, baas::BAASCliOptionKind::UINT64};
        mixed.values["--control-out-handle"] = {"12", 0, 12, false, baas::BAASCliOptionKind::UINT64};
        mixed.values["--control-in-fd"] = {"3", 3, 0, false, baas::BAASCliOptionKind::INT64};
        mixed.values["--control-out-fd"] = {"4", 4, 0, false, baas::BAASCliOptionKind::INT64};
        ctrl_err.clear();
        REQUIRE(!baas::baas_bind_control_handle_options(mixed, ctrl, ctrl_err) && !ctrl_err.empty(),
                "Direct binder must reject mixed handle and fd pairs");
    }

    // check positional & required checks (exit code 1)
    REQUIRE(baas::baas_cli_parse({"BAAS_APP", "check", "--server", "CN", "--stdin"}).exit_code == 1, "check requires --language");
    REQUIRE(baas::baas_cli_parse({"BAAS_APP", "check", "--server", "CN", "--language", "zh-cn"}).exit_code == 1,
            "check requires --stdin or <file>");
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
    };

    const std::vector<RedactCase> cases = {
        {{"BAAS_APP", "mcp", "--workspace", "/ws", "--token=MY_SECRET_123"}, "MY_SECRET_123", "Unsupported option: --token", 1},
        {{"BAAS_APP", "--mcp", "--workspace", "/ws", "--token=reject-this-placeholder"}, "reject-this-placeholder", "Unsupported option: --token", 1},
        {{"BAAS_APP", "fight", "--ipc-token=SECRET_IPC_999"}, "SECRET_IPC_999", "Unsupported option: --ipc-token", 2},
        {{"BAAS_APP", "ocr", "serve", "--secret-key=VAL_XYZ_777"}, "VAL_XYZ_777", "Unsupported option: --secret-key", 2},
        {{"BAAS_APP", "info", "-x=SHORT_SECRET_42"}, "SHORT_SECRET_42", "Unsupported option: -x", 2},
        {{"BAAS_APP", "info", "--=EMPTY_LONG_SECRET"}, "EMPTY_LONG_SECRET", "Unsupported option: --", 2},
        {{"BAAS_APP", "info", "-=EMPTY_SHORT_SECRET"}, "EMPTY_SHORT_SECRET", "Unsupported option: -", 2},
        {{"BAAS_APP", "ocr", "serve", "--host="}, "=", "Missing value for --host", 2},
        {{"BAAS_APP", "info", "--project-dir="}, "=", "Missing value for --project-dir", 2},
        {{"BAAS_APP", "info", "--json=FLAG_SECRET_88"}, "FLAG_SECRET_88", "--json", 2},
        {{"BAAS_APP", "fight", "--help=HELP_SECRET_55"}, "HELP_SECRET_55", "--help", 2},
        {{"BAAS_APP", "ocr", "serve", "--port=PORT_SECRET_11"}, "PORT_SECRET_11", "--port", 2},
        {{"BAAS_APP", "fight", "--log-mode=MODE_SECRET_22"}, "MODE_SECRET_22", "--log-mode", 2}
    };

    for (const auto& c : cases) {
        const auto res = baas::baas_cli_parse(c.args);
        REQUIRE(!res.ok(), "Secret redaction case must fail");
        REQUIRE(res.exit_code == c.expected_exit, "Unexpected exit code in redaction case: " + res.error_message);
        REQUIRE(contains_text(res.error_message, c.expected_substring),
                "Expected substring '" + c.expected_substring + "' in '" + res.error_message + "'");
        REQUIRE(!contains_text(res.error_message, c.secret),
                "SECRET LEAKED in error message: " + res.error_message);
    }
}

void test_three_level_help_generation()
{
    // Level 1: Root help (no args, --help, -h)
    for (const std::vector<std::string>& args : std::vector<std::vector<std::string>>{
            {"BAAS_APP"}, {"BAAS_APP", "--help"}, {"BAAS_APP", "-h"}}) {
        const auto res = baas::baas_cli_parse(args);
        REQUIRE(res.is_help() && res.exit_code == 0, "Root help must succeed with exit 0");
        REQUIRE(contains_text(res.help_text, "Usage:"), "Root help must contain Usage:");
        for (const std::string_view leaf : baas::BAASCliRegistry::collect_leaf_command_paths()) {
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
        for (const auto* sub : baas::baas_ocr_group_command_spec().subcommands) {
            REQUIRE(contains_text(res.help_text, std::string(sub->name)),
                    "ocr group help missing subcommand: " + std::string(sub->name));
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
        const auto* spec = baas::BAASCliRegistry::find_by_id(expected_id);
        REQUIRE(spec != nullptr, "Spec must exist in registry: " + expected_id);
        for (const auto& opt : spec->options) {
            REQUIRE(contains_text(res.help_text, std::string(opt.long_name)),
                    "Leaf help for " + expected_id + " missing option " + std::string(opt.long_name));
        }
    }

    // Verify multi-group commands render explicit option group headings
    const auto fight_help = baas::baas_cli_parse({"BAAS_APP", "fight", "--help"});
    REQUIRE(contains_text(fight_help.help_text, "Logging Options:") &&
                    contains_text(fight_help.help_text, "Control Channel Options:") &&
                    contains_text(fight_help.help_text, "Supervision Options:"),
            "fight --help must render option group headings");
}

void test_legacy_shim_compatibility()
{
    // -V and --version
    {
        const auto v1 = baas::baas_cli_parse({"BAAS_APP", "-V"});
        REQUIRE(v1.ok() && v1.command_id == "version" && v1.legacy_invocation && v1.legacy_source == "-V",
                "-V must normalize to legacy version");
        const auto v2 = baas::baas_cli_parse({"BAAS_APP", "--version", "--json"});
        REQUIRE(v2.ok() && v2.command_id == "version" && v2.legacy_invocation && v2.flag_value("--json"),
                "--version --json must normalize to legacy version");
        const auto v_bad = baas::baas_cli_parse({"BAAS_APP", "-V", "--bad"});
        REQUIRE(!v_bad.ok() && v_bad.exit_code == 2, "-V --bad must exit 2");
    }

    // Legacy --check (leading and trailing)
    {
        const auto c1 = baas::baas_cli_parse({"BAAS_APP", "--check", "--server", "CN", "--language", "zh-cn", "--stdin"});
        const auto c2 = baas::baas_cli_parse({"BAAS_APP", "--server", "CN", "--language", "zh-cn", "--stdin", "--check"});
        REQUIRE(c1.ok() && c1.command_id == "check" && c1.legacy_invocation, "leading --check must succeed");
        REQUIRE(c2.ok() && c2.command_id == "check" && c2.legacy_invocation, "trailing --check must succeed");
        REQUIRE(c1.string_value("--server") == c2.string_value("--server") && c1.flag_value("--stdin") == c2.flag_value("--stdin"),
                "leading and trailing --check must bind identically");

        const auto c_missing = baas::baas_cli_parse({"BAAS_APP", "--server", "CN", "--check", "--language"});
        REQUIRE(!c_missing.ok() && c_missing.exit_code == 1, "legacy --check missing value must exit 1");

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

    // Legacy --mcp (leading and mid-args)
    {
        const auto m1 = baas::baas_cli_parse({"BAAS_APP", "--mcp", "--workspace", "/ws", "--transport", "http", "--port", "0"});
        REQUIRE(m1.ok() && m1.command_id == "mcp" && m1.legacy_invocation && m1.legacy_source == "--mcp",
                "leading --mcp must succeed");

        const auto m_missing = baas::baas_cli_parse({"BAAS_APP", "--transport", "stdio", "--mcp", "--workspace"});
        REQUIRE(!m_missing.ok() && m_missing.exit_code == 1, "legacy --mcp missing value must exit 1");
    }

    // Exclusive mode conflicts
    REQUIRE(baas::baas_cli_parse({"BAAS_APP", "--mcp", "--check"}).exit_code == 1, "--mcp --check must exit 1");
    REQUIRE(baas::baas_cli_parse({"BAAS_APP", "--check", "--check"}).exit_code == 1, "duplicate --check must exit 1");
    REQUIRE(baas::baas_cli_parse({"BAAS_APP", "fight", "--mcp"}).exit_code == 2, "fight --mcp must exit 2");
    REQUIRE(baas::baas_cli_parse({"BAAS_APP", "mcp", "--check"}).exit_code == 1, "mcp --check must exit 1");
    REQUIRE(baas::baas_cli_parse({"BAAS_APP", "info", "--project-dir", "check", "--bad"}).exit_code == 2,
            "info --project-dir check --bad must treat check as value and exit 2");

    // Implicit legacy fight
    {
        const auto f_ok = baas::baas_cli_parse({"BAAS_APP", "--workflow-file", "axis.json", "--skip-enter-fight"});
        REQUIRE(f_ok.ok() && f_ok.command_id == "fight" && f_ok.legacy_invocation &&
                        f_ok.legacy_source == "implicit-fight" && f_ok.flag_value("--skip-enter-fight"),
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
    REQUIRE(with_flag.ok() && with_flag.flag_value("--stdin"), "Standalone check must tolerate --check");

    const auto help = baas::baas_parse_standalone_check_args({"baas_workflow_check", "--help"});
    REQUIRE(help.is_help() && help.exit_code == 0 && contains_text(help.help_text, "Usage: baas_workflow_check"),
            "Standalone check --help must format with baas_workflow_check program name");

    const auto unknown = baas::baas_parse_standalone_check_args({"baas_workflow_check", "--unknown-flag"});
    REQUIRE(!unknown.ok() && unknown.exit_code == 1, "Standalone unknown flag must exit 1");
}

void test_info_and_version_payloads()
{
    // Version command output checks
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
    }

    // Info command payload: capabilities, accurate scrcpy flag, asset & OCR language detection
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
        REQUIRE(report.at("compiled_features").at("scrcpy") == baas::baas_compiled_feature_scrcpy(),
                "scrcpy must match compile-time macro state");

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
        test_lexer_tokens_and_edge_cases();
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
