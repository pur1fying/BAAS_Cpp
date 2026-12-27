#ifndef BAAS_CPP_APPS_BAAS_CLI_BAASOCRCOMMAND_H_
#define BAAS_CPP_APPS_BAAS_CLI_BAASOCRCOMMAND_H_

#include <string>

#include "cli/BAASCliCore.h"
#include "core_defines.h"

BAAS_NAMESPACE_BEGIN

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

[[nodiscard]] const BAASCliCommandSpec& baas_ocr_group_command_spec() noexcept;

[[nodiscard]] const BAASCliCommandSpec& baas_ocr_run_command_spec() noexcept;

[[nodiscard]] const BAASCliCommandSpec& baas_ocr_test_command_spec() noexcept;

[[nodiscard]] const BAASCliCommandSpec& baas_ocr_serve_command_spec() noexcept;

[[nodiscard]] bool baas_bind_ocr_run_options(
        const BAASCliParseResult& parsed,
        BAASOcrRunOptions& out,
        std::string& error
);

[[nodiscard]] bool baas_bind_ocr_test_options(
        const BAASCliParseResult& parsed,
        BAASOcrTestOptions& out,
        std::string& error
);

[[nodiscard]] bool baas_bind_ocr_serve_options(
        const BAASCliParseResult& parsed,
        BAASOcrServeOptions& out,
        std::string& error
);

BAAS_NAMESPACE_END

#endif // BAAS_CPP_APPS_BAAS_CLI_BAASOCRCOMMAND_H_
