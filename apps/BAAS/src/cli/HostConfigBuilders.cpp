#include "cli/HostConfigBuilders.h"

#include <algorithm>

#include "BAASLocalHttp.h"
#include "RuntimePaths.h"
#include "utils/BAASTextUtil.h"

BAAS_NAMESPACE_BEGIN

namespace {

void append_unique_secret(
        std::vector<std::string>& dest,
        const std::string& secret
)
{
    if (secret.empty()) {
        return;
    }
    if (std::find(dest.begin(), dest.end(), secret) == dest.end()) {
        dest.push_back(secret);
    }
}

} // namespace

BAASLogConfig baas_make_log_config(
        const BAASLoggingOptions& opts,
        const std::filesystem::path& project_dir,
        const std::string& role,
        const std::string& run_id,
        const std::vector<std::string>& extra_redact_secrets
)
{
    BAASLogConfig log_cfg;
    log_cfg.role = role;
    log_cfg.run_id = run_id;
    log_cfg.stderr_format =
            (opts.log_format == "json") ? BAASLogFormat::JSONL : BAASLogFormat::TEXT;
    // Default file logs to structured JSONL unless `--log-format text` was explicitly passed.
    log_cfg.file_format = (opts.has_log_format && opts.log_format == "text")
            ? BAASLogFormat::TEXT
            : BAASLogFormat::JSONL;

    BAASLogLevel level = BAASLogLevel::INFO;
    if (!opts.log_level.empty() && baas_try_parse_log_level(opts.log_level, level)) {
        log_cfg.default_level = level;
    }
    // Keep sink level floors at TRACE so dynamic host.set_log_level lowering works at runtime.
    log_cfg.stderr_level = BAASLogLevel::TRACE;
    log_cfg.file_level = BAASLogLevel::TRACE;

    const std::filesystem::path default_log_dir =
            RuntimePaths::from_project_dir(project_dir).output_dir;
    if (opts.log_mode == "null") {
        log_cfg.mode = BAASLogMode::NULL_SINK;
    } else if (opts.log_mode == "file") {
        log_cfg.mode = BAASLogMode::FILE_ONLY;
        log_cfg.log_dir = opts.log_dir.empty()
                ? default_log_dir
                : BAASTextUtil::utf8_to_path(opts.log_dir);
    } else if (opts.log_mode == "stderr_and_file") {
        log_cfg.mode = BAASLogMode::STDERR_AND_FILE;
        log_cfg.log_dir = opts.log_dir.empty()
                ? default_log_dir
                : BAASTextUtil::utf8_to_path(opts.log_dir);
    } else {
        log_cfg.mode = BAASLogMode::STDERR_ONLY;
    }

    append_unique_secret(log_cfg.redact_secrets, raw_ipc_token_from_environment());
    for (const std::string& secret : extra_redact_secrets) {
        append_unique_secret(log_cfg.redact_secrets, secret);
    }
    return log_cfg;
}

BAASControlChannelConfig baas_make_control_channel_config(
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

BAAS_NAMESPACE_END
