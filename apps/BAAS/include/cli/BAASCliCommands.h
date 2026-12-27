#ifndef BAAS_CPP_CLI_BAASCLICOMMANDS_H_
#define BAAS_CPP_CLI_BAASCLICOMMANDS_H_

#include <string>
#include <string_view>
#include <vector>

#include "cli/BAASCliCore.h"
#include "core_defines.h"
#include "module/auto_fight/workflow/WorkflowCheckCli.h"

BAAS_NAMESPACE_BEGIN

using BAASCheckOptions = WorkflowCheckRunOptions;

struct BAASFightOptions {
    BAASProjectDirOptions project;
    BAASLoggingOptions logging;
    BAASSupervisionOptions supervision;
    BAASControlHandleOptions control;
    BAASOcrClientOptions ocr_client;
    std::string run_config = "default_config";
    std::string workflow_name;
    std::string workflow_file;
    std::string workflow_id;
    std::string run_id;
    std::string event_stream;
    bool skip_enter_fight = false;
};

struct BAASOcrRunOptions {
    BAASJsonOutputOptions output;
    BAASProjectDirOptions project;
    BAASOcrClientOptions ocr_client;
    std::string lang;
    std::string image;
    std::string candidates;
    int gpu_id = -1;
    bool has_gpu_id = false;
    bool single_line = false;
};

struct BAASOcrTestOptions {
    BAASJsonOutputOptions output;
    BAASProjectDirOptions project;
    std::string lang = "all";
    int gpu_id = -1;
    bool has_gpu_id = false;
};

struct BAASOcrServeOptions {
    BAASProjectDirOptions project;
    BAASLoggingOptions logging;
    BAASSupervisionOptions supervision;
    BAASControlHandleOptions control;
    std::string host = "127.0.0.1";
    int port = 0;
    int max_queue = 32;
    bool no_auth = false;
    std::string runtime_file;
};

struct BAASMcpOptions {
    BAASLoggingOptions logging;
    BAASSupervisionOptions supervision;
    BAASControlHandleOptions control;
    std::string workspace;
    std::string transport = "stdio";
    std::string host = "127.0.0.1";
    int port = 0;
    bool require_auth = false;
    bool no_auth = false;
};

[[nodiscard]] bool baas_is_loopback_host(std::string_view host) noexcept;
[[nodiscard]] bool baas_is_mcp_loopback_host(std::string_view host) noexcept;

[[nodiscard]] const BAASCliCommandSpec& baas_check_command_spec() noexcept;
[[nodiscard]] const BAASCliCommandSpec& baas_fight_command_spec() noexcept;
[[nodiscard]] const BAASCliCommandSpec& baas_ocr_group_command_spec() noexcept;
[[nodiscard]] const BAASCliCommandSpec& baas_ocr_run_command_spec() noexcept;
[[nodiscard]] const BAASCliCommandSpec& baas_ocr_test_command_spec() noexcept;
[[nodiscard]] const BAASCliCommandSpec& baas_ocr_serve_command_spec() noexcept;
[[nodiscard]] const BAASCliCommandSpec& baas_mcp_command_spec() noexcept;

[[nodiscard]] bool baas_bind_check_options(const BAASCliParseResult& parsed, BAASCheckOptions& out, std::string& error);
[[nodiscard]] BAASCliParseResult baas_parse_standalone_check_args(const std::vector<std::string>& utf8_args, std::string_view program_name = "baas_workflow_check") noexcept;
[[nodiscard]] bool baas_bind_fight_options(const BAASCliParseResult& parsed, BAASFightOptions& out, std::string& error);
[[nodiscard]] bool baas_bind_ocr_run_options(const BAASCliParseResult& parsed, BAASOcrRunOptions& out, std::string& error);
[[nodiscard]] bool baas_bind_ocr_test_options(const BAASCliParseResult& parsed, BAASOcrTestOptions& out, std::string& error);
[[nodiscard]] bool baas_bind_ocr_serve_options(const BAASCliParseResult& parsed, BAASOcrServeOptions& out, std::string& error);
[[nodiscard]] bool baas_bind_mcp_options(const BAASCliParseResult& parsed, BAASMcpOptions& out, std::string& error);

BAAS_NAMESPACE_END

#endif // BAAS_CPP_CLI_BAASCLICOMMANDS_H_
