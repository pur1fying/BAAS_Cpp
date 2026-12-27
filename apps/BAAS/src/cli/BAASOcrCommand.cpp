#include "cli/BAASOcrCommand.h"

#include <array>

BAAS_NAMESPACE_BEGIN

namespace {

constexpr std::array<std::string_view, 6> kOcrTestLanguages = {
    "all",
    "en-us",
    "ja-jp",
    "ko-kr",
    "zh-cn",
    "zh-tw"
};

constexpr std::array<std::string_view, 2> kGpuIdRemoteExcludes = {
    "--server-url",
    "--runtime-file"
};

constexpr std::array<std::string_view, 1> kNoAuthExcludesParentPid = {
    "--parent-pid"
};

constexpr std::array<std::string_view, 6> kOcrServeCapabilities = {
    "ocr.serve.v1",
    "ocr.http.v1",
    "ocr.health.v1",
    "ocr.shm.v1",
    "ocr.priority.v1",
    "ocr.auth_token.v1"
};

constexpr std::array<BAASCliOptionSpec, 9> kOcrRunOptions = {
    kBAASOptJson,
    kBAASOptProjectDir,
    BAASCliOptionSpec{
        .long_name = "--lang",
        .kind = BAASCliOptionKind::STRING,
        .group = BAASCliOptionGroupId::GENERAL,
        .value_name = "<lang>",
        .description = "OCR language model key (e.g. en-us, zh-cn)",
        .required = true
    },
    BAASCliOptionSpec{
        .long_name = "--image",
        .kind = BAASCliOptionKind::STRING,
        .group = BAASCliOptionGroupId::GENERAL,
        .value_name = "<path>",
        .description = "Path to input image file",
        .required = true
    },
    BAASCliOptionSpec{
        .long_name = "--gpu-id",
        .kind = BAASCliOptionKind::INT64,
        .group = BAASCliOptionGroupId::GENERAL,
        .value_name = "<id>",
        .default_text = "-1",
        .description = "Device GPU index (-1 for CPU)",
        .min_i64 = -1,
        .max_i64 = 65535,
        .excludes = kGpuIdRemoteExcludes
    },
    BAASCliOptionSpec{
        .long_name = "--single-line",
        .kind = BAASCliOptionKind::FLAG,
        .group = BAASCliOptionGroupId::GENERAL,
        .description = "Recognize input as a single cropped text line"
    },
    BAASCliOptionSpec{
        .long_name = "--candidates",
        .kind = BAASCliOptionKind::STRING,
        .group = BAASCliOptionGroupId::GENERAL,
        .value_name = "<chars>",
        .description = "Optional candidate character filter set"
    },
    kBAASOptRuntimeFile,
    kBAASOptServerUrl
};

constexpr BAASCliCommandSpec kOcrRunCommandSpec = {
    .id = "ocr.run",
    .name = "run",
    .full_path = "ocr run",
    .summary = "Run single-image OCR locally or against a running OCR server",
    .description = "Recognize text in one image using local models or a managed loopback OCR server.",
    .options = kOcrRunOptions,
    .cli_error_exit_code = 2
};

constexpr std::array<BAASCliOptionSpec, 4> kOcrTestOptions = {
    kBAASOptJson,
    kBAASOptProjectDir,
    BAASCliOptionSpec{
        .long_name = "--lang",
        .kind = BAASCliOptionKind::ENUM,
        .group = BAASCliOptionGroupId::GENERAL,
        .value_name = "<lang>",
        .default_text = "all",
        .description = "Language suite target to verify",
        .allowed_values = kOcrTestLanguages
    },
    BAASCliOptionSpec{
        .long_name = "--gpu-id",
        .kind = BAASCliOptionKind::INT64,
        .group = BAASCliOptionGroupId::GENERAL,
        .value_name = "<id>",
        .default_text = "-1",
        .description = "Device GPU index (-1 for CPU)",
        .min_i64 = -1,
        .max_i64 = 65535
    }
};

constexpr BAASCliCommandSpec kOcrTestCommandSpec = {
    .id = "ocr.test",
    .name = "test",
    .full_path = "ocr test",
    .summary = "Run built-in OCR model self-check suite",
    .description = "Verify installed OCR detector and recognizer models against bundled test samples.",
    .options = kOcrTestOptions,
    .cli_error_exit_code = 2
};

constexpr std::array<BAASCliOptionSpec, 16> kOcrServeOptions = {
    kBAASOptProjectDir,
    BAASCliOptionSpec{
        .long_name = "--host",
        .kind = BAASCliOptionKind::STRING,
        .group = BAASCliOptionGroupId::NETWORK,
        .value_name = "<ip>",
        .default_text = "127.0.0.1",
        .description = "Loopback bind address"
    },
    BAASCliOptionSpec{
        .long_name = "--port",
        .kind = BAASCliOptionKind::INT64,
        .group = BAASCliOptionGroupId::NETWORK,
        .value_name = "<port>",
        .default_text = "0",
        .description = "TCP bind port (0 for ephemeral port)",
        .min_i64 = 0,
        .max_i64 = 65535
    },
    BAASCliOptionSpec{
        .long_name = "--max-queue",
        .kind = BAASCliOptionKind::INT64,
        .group = BAASCliOptionGroupId::NETWORK,
        .value_name = "<n>",
        .default_text = "32",
        .description = "Maximum queued OCR requests",
        .min_i64 = 2,
        .max_i64 = 64
    },
    BAASCliOptionSpec{
        .long_name = "--no-auth",
        .kind = BAASCliOptionKind::FLAG,
        .group = BAASCliOptionGroupId::NETWORK,
        .description = "Disable loopback token authentication (unmanaged local dev only)",
        .excludes = kNoAuthExcludesParentPid
    },
    kBAASOptRuntimeFile,
    kBAASOptParentPid,
    kBAASOptLogMode,
    kBAASOptLogFormat,
    kBAASOptLogDir,
    kBAASOptLogLevel,
    kBAASOptControlInHandle,
    kBAASOptControlOutHandle,
    kBAASOptControlInFd,
    kBAASOptControlOutFd,
    kBAASOptControlMode
};

constexpr BAASCliCommandSpec kOcrServeCommandSpec = {
    .id = "ocr.serve",
    .name = "serve",
    .full_path = "ocr serve",
    .summary = "Start the resident loopback OCR inference server",
    .description = "Serve authenticated loopback HTTP and shared-memory OCR inference requests.",
    .options = kOcrServeOptions,
    .capabilities = kOcrServeCapabilities,
    .validate_fn = &baas_validate_control_handle_options,
    .cli_error_exit_code = 2
};

constexpr std::array<const BAASCliCommandSpec*, 3> kOcrSubcommands = {
    &kOcrRunCommandSpec,
    &kOcrTestCommandSpec,
    &kOcrServeCommandSpec
};

constexpr BAASCliCommandSpec kOcrGroupCommandSpec = {
    .id = "ocr",
    .name = "ocr",
    .full_path = "ocr",
    .summary = "OCR single-image recognition, self-check, and resident server commands",
    .description = "Manage OCR inference via subcommands: run, test, and serve.",
    .subcommands = kOcrSubcommands,
    .cli_error_exit_code = 2
};

} // namespace

const BAASCliCommandSpec& baas_ocr_group_command_spec() noexcept
{
    return kOcrGroupCommandSpec;
}

const BAASCliCommandSpec& baas_ocr_run_command_spec() noexcept
{
    return kOcrRunCommandSpec;
}

const BAASCliCommandSpec& baas_ocr_test_command_spec() noexcept
{
    return kOcrTestCommandSpec;
}

const BAASCliCommandSpec& baas_ocr_serve_command_spec() noexcept
{
    return kOcrServeCommandSpec;
}

bool baas_bind_ocr_run_options(
        const BAASCliParseResult& parsed,
        BAASOcrRunOptions& out,
        std::string& error
)
{
    if (!parsed.ok() || parsed.command_id != "ocr.run") {
        error = "Parse result does not target the ocr run command";
        return false;
    }
    out = {};
    baas_bind_json_output_options(parsed, out.output);
    baas_bind_project_dir_options(parsed, out.project);
    baas_bind_ocr_client_options(parsed, out.ocr_client);
    out.lang = parsed.string_value("--lang");
    out.image = parsed.string_value("--image");
    out.candidates = parsed.string_value("--candidates");
    out.has_gpu_id = parsed.has_option("--gpu-id");
    out.gpu_id = static_cast<int>(parsed.i64_value("--gpu-id", -1));
    out.single_line = parsed.flag_value("--single-line");
    return true;
}

bool baas_bind_ocr_test_options(
        const BAASCliParseResult& parsed,
        BAASOcrTestOptions& out,
        std::string& error
)
{
    if (!parsed.ok() || parsed.command_id != "ocr.test") {
        error = "Parse result does not target the ocr test command";
        return false;
    }
    out = {};
    baas_bind_json_output_options(parsed, out.output);
    baas_bind_project_dir_options(parsed, out.project);
    out.lang = parsed.string_value("--lang", "all");
    out.has_gpu_id = parsed.has_option("--gpu-id");
    out.gpu_id = static_cast<int>(parsed.i64_value("--gpu-id", -1));
    return true;
}

bool baas_bind_ocr_serve_options(
        const BAASCliParseResult& parsed,
        BAASOcrServeOptions& out,
        std::string& error
)
{
    if (!parsed.ok() || parsed.command_id != "ocr.serve") {
        error = "Parse result does not target the ocr serve command";
        return false;
    }
    out = {};
    baas_bind_project_dir_options(parsed, out.project);
    baas_bind_logging_options(parsed, out.logging);
    baas_bind_supervision_options(parsed, out.supervision);
    if (!baas_bind_control_handle_options(parsed, out.control, error)) {
        return false;
    }
    out.host = parsed.string_value("--host", "127.0.0.1");
    out.port = static_cast<int>(parsed.i64_value("--port", 0));
    out.max_queue = static_cast<int>(parsed.i64_value("--max-queue", 32));
    out.no_auth = parsed.flag_value("--no-auth");
    out.runtime_file = parsed.string_value("--runtime-file");
    return true;
}

BAAS_NAMESPACE_END
