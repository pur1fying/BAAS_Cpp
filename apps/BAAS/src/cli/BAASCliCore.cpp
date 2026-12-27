#include "cli/BAASCliCore.h"

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <system_error>

#include "cli/BAASCliHelpFormatter.h"
#include "cli/BAASCliLegacyShim.h"
#include "cli/BAASCliLexer.h"
#include "cli/BAASCliRegistry.h"

BAAS_NAMESPACE_BEGIN

namespace {

const BAASCliOptionSpec* find_option_spec(
        const BAASCliCommandSpec& spec,
        const BAASCliToken& token
) noexcept
{
    for (const BAASCliOptionSpec& opt : spec.options) {
        if (token.kind == BAASCliTokenKind::LONG_OPTION && opt.long_name == token.name) {
            return &opt;
        }
        if (token.kind == BAASCliTokenKind::SHORT_OPTION && opt.short_name != '\0' &&
            token.name.size() == 2 && token.name[1] == opt.short_name) {
            return &opt;
        }
    }
    return nullptr;
}

std::string format_allowed_values(std::span<const std::string_view> allowed)
{
    std::string out;
    for (std::size_t i = 0; i < allowed.size(); ++i) {
        if (i > 0) {
            out.push_back('|');
        }
        out.append(allowed[i]);
    }
    return out;
}

BAASCliParseResult make_error(
        const BAASCliCommandSpec* spec,
        int exit_code,
        std::string message,
        bool legacy,
        std::string legacy_source
)
{
    BAASCliParseResult res;
    res.status = BAASCliParseStatus::ERR;
    res.command_spec = spec;
    if (spec != nullptr) {
        res.command_id = std::string(spec->id);
    }
    res.legacy_invocation = legacy;
    res.legacy_source = std::move(legacy_source);
    res.exit_code = exit_code;
    res.error_message = std::move(message);
    return res;
}

bool bind_typed_value(
        const BAASCliOptionSpec& opt,
        std::string_view raw_val,
        BAASCliBoundValue& out,
        std::string& error
)
{
    const std::string key(opt.long_name);
    out.kind = opt.kind;
    if (opt.kind == BAASCliOptionKind::STRING) {
        out.raw_string = std::string(raw_val);
        return true;
    }
    if (opt.kind == BAASCliOptionKind::ENUM) {
        const bool ok = std::any_of(
                opt.allowed_values.begin(),
                opt.allowed_values.end(),
                [&](std::string_view v) { return v == raw_val; }
        );
        if (!ok) {
            error = "Invalid value for " + key + " (expected: " + format_allowed_values(opt.allowed_values) + ")";
            return false;
        }
        out.raw_string = std::string(raw_val);
        return true;
    }
    const char* begin = raw_val.data();
    const char* end = begin + raw_val.size();
    if (opt.kind == BAASCliOptionKind::INT64) {
        std::int64_t num = 0;
        const auto [ptr, ec] = std::from_chars(begin, end, num);
        if (ec != std::errc{} || ptr != end || num < opt.min_i64 || num > opt.max_i64) {
            error = "Invalid integer value for " + key;
            return false;
        }
        out.raw_string = std::string(raw_val);
        out.i64_value = num;
        return true;
    }
    std::uint64_t num = 0;
    const auto [ptr, ec] = std::from_chars(begin, end, num);
    if (ec != std::errc{} || ptr != end || num < opt.min_u64 || num > opt.max_u64) {
        error = "Invalid unsigned integer value for " + key;
        return false;
    }
    out.raw_string = std::string(raw_val);
    out.u64_value = num;
    return true;
}

bool validate_post_bind_rules(
        const BAASCliCommandSpec& spec,
        const BAASCliParseResult& result,
        std::string& error
)
{
    for (const BAASCliOptionSpec& opt : spec.options) {
        const std::string key(opt.long_name);
        const bool present = result.values.contains(key);
        if (opt.required && !present) {
            error = "Missing required option: " + key;
            return false;
        }
        if (!present) {
            continue;
        }
        for (const std::string_view excluded : opt.excludes) {
            if (result.values.contains(std::string(excluded))) {
                error = "Conflicting options: " + key + " cannot be used with " + std::string(excluded);
                return false;
            }
        }
        for (const std::string_view needed : opt.needs) {
            if (!result.values.contains(std::string(needed))) {
                error = "Option " + key + " requires " + std::string(needed);
                return false;
            }
        }
    }

    if (spec.positionals.max_count > 0) {
        std::string_view active_excl;
        for (const std::string_view excl : spec.positionals.excludes_options) {
            if (result.values.contains(std::string(excl))) {
                active_excl = excl;
                break;
            }
        }
        if (!active_excl.empty() && !result.positionals.empty()) {
            error = "Specify exactly one of " + std::string(active_excl) + " or " + std::string(spec.positionals.name);
            return false;
        }
        if (spec.positionals.required_unless_excluded && active_excl.empty() && result.positionals.empty()) {
            const std::string alt = spec.positionals.excludes_options.empty()
                    ? std::string(spec.positionals.name)
                    : std::string(spec.positionals.excludes_options.front()) + " or " +
                      std::string(spec.positionals.name);
            error = "Specify exactly one of " + alt;
            return false;
        }
        if (active_excl.empty() && result.positionals.size() < spec.positionals.min_count) {
            error = "Missing required positional argument: " + std::string(spec.positionals.name);
            return false;
        }
    }

    if (spec.validate_fn != nullptr && !spec.validate_fn(result, error)) {
        return false;
    }
    return true;
}

BAASCliParseResult bind_spec_args(
        const BAASCliCommandSpec& spec,
        const std::vector<std::string>& args,
        std::size_t first_arg_index,
        std::string_view program_name,
        bool omit_command_path,
        bool legacy,
        const std::string& legacy_source
)
{
    auto fail = [&](std::string msg) {
        return make_error(&spec, spec.cli_error_exit_code, std::move(msg), legacy, legacy_source);
    };

    BAASCliParseResult result;
    result.command_spec = &spec;
    result.command_id = std::string(spec.id);
    result.legacy_invocation = legacy;
    result.legacy_source = legacy_source;
    result.normalized_args = args;

    BAASCliLexer lexer(args, first_arg_index);
    while (true) {
        const BAASCliToken token = lexer.next();
        if (token.kind == BAASCliTokenKind::END) {
            break;
        }
        if (token.kind == BAASCliTokenKind::POSITIONAL) {
            if (spec.positionals.max_count == 0) {
                return fail("Unexpected positional argument");
            }
            if (result.positionals.size() >= spec.positionals.max_count) {
                return fail("Too many positional arguments");
            }
            result.positionals.emplace_back(token.name);
            continue;
        }
        if (token.name == "--help" || token.name == "-h") {
            if (token.has_inline_value) {
                return fail("Flag option does not accept a value: --help");
            }
            result.status = BAASCliParseStatus::HELP;
            result.exit_code = 0;
            result.help_text = BAASCliHelpFormatter::format_command_help(spec, program_name, omit_command_path);
            return result;
        }

        const BAASCliOptionSpec* opt = find_option_spec(spec, token);
        if (opt == nullptr) {
            // Zero-echo: report ONLY token.name (before any '='), never the value.
            return fail("Unsupported option: " + std::string(token.name));
        }

        const std::string key(opt->long_name);
        if (result.values.contains(key)) {
            return fail("Duplicate option: " + key);
        }
        if (opt->kind == BAASCliOptionKind::FLAG) {
            if (token.has_inline_value) {
                return fail("Flag option does not accept a value: " + key);
            }
            result.values.emplace(key, BAASCliBoundValue{"true", 0, 0, true, BAASCliOptionKind::FLAG});
            continue;
        }

        std::string_view raw_val;
        if (!lexer.take_value(token, raw_val) || (raw_val.empty() && !opt->allow_empty_value)) {
            return fail("Missing value for " + key);
        }

        BAASCliBoundValue bound;
        std::string err;
        if (!bind_typed_value(*opt, raw_val, bound, err)) {
            return fail(std::move(err));
        }
        result.values.emplace(key, std::move(bound));
    }

    std::string post_err;
    if (!validate_post_bind_rules(spec, result, post_err)) {
        return fail(std::move(post_err));
    }
    result.status = BAASCliParseStatus::OK;
    result.exit_code = 0;
    return result;
}

} // namespace

bool BAASCliParseResult::has_option(std::string_view long_name) const
{
    return values.contains(std::string(long_name));
}

std::string BAASCliParseResult::string_value(std::string_view long_name, std::string_view fallback) const
{
    const auto it = values.find(std::string(long_name));
    return it == values.end() ? std::string(fallback) : it->second.raw_string;
}

std::int64_t BAASCliParseResult::i64_value(std::string_view long_name, std::int64_t fallback) const
{
    const auto it = values.find(std::string(long_name));
    return it == values.end() ? fallback : it->second.i64_value;
}

std::uint64_t BAASCliParseResult::u64_value(std::string_view long_name, std::uint64_t fallback) const
{
    const auto it = values.find(std::string(long_name));
    return it == values.end() ? fallback : it->second.u64_value;
}

bool BAASCliParseResult::flag_value(std::string_view long_name) const
{
    const auto it = values.find(std::string(long_name));
    return it != values.end() && it->second.bool_value;
}

BAASCliParseResult baas_cli_parse_for_spec(
        const BAASCliCommandSpec& spec,
        const std::vector<std::string>& utf8_args,
        std::size_t first_arg_index,
        std::string_view program_name,
        bool omit_command_path
) noexcept
{
    try {
        const BAASCliArgCollectResult validated = baas_collect_utf8_args_from_utf8(utf8_args);
        if (!validated.ok) {
            return make_error(&spec, spec.cli_error_exit_code, validated.error_message, false, {});
        }
        return bind_spec_args(spec, validated.args, first_arg_index, program_name, omit_command_path, false, {});
    } catch (...) {
        return make_error(&spec, spec.cli_error_exit_code, "Internal CLI parse error", false, {});
    }
}

BAASCliParseResult baas_cli_parse(
        const std::vector<std::string>& utf8_args,
        std::string_view program_name
) noexcept
{
    try {
        const BAASCliArgCollectResult validated = baas_collect_utf8_args_from_utf8(utf8_args);
        if (!validated.ok) {
            return make_error(nullptr, 2, validated.error_message, false, {});
        }
        const BAASCliShimResult shimmed = BAASCliLegacyShim::normalize(validated.args);
        if (!shimmed.ok) {
            return make_error(nullptr, shimmed.error_exit_code, shimmed.error_message,
                              shimmed.legacy_invocation, shimmed.legacy_source);
        }
        if (shimmed.root_help) {
            BAASCliParseResult help_res;
            help_res.status = BAASCliParseStatus::HELP;
            help_res.help_text = BAASCliHelpFormatter::format_root_help(program_name);
            help_res.normalized_args = shimmed.normalized_args;
            return help_res;
        }

        const std::vector<std::string>& args = shimmed.normalized_args;
        const BAASCliCommandSpec* cmd = BAASCliRegistry::find_root_command(args[1]);
        if (cmd == nullptr) {
            return make_error(nullptr, 2, "Unknown command", shimmed.legacy_invocation, shimmed.legacy_source);
        }

        std::size_t first_opt = 2;
        if (cmd->is_group()) {
            if (args.size() <= 2) {
                return make_error(cmd, cmd->cli_error_exit_code,
                                  "Missing subcommand for " + std::string(cmd->full_path),
                                  shimmed.legacy_invocation, shimmed.legacy_source);
            }
            if (args[2] == "--help" || args[2] == "-h") {
                BAASCliParseResult help_res;
                help_res.status = BAASCliParseStatus::HELP;
                help_res.command_spec = cmd;
                help_res.command_id = std::string(cmd->id);
                help_res.help_text = BAASCliHelpFormatter::format_group_help(*cmd, program_name);
                help_res.normalized_args = args;
                return help_res;
            }
            const BAASCliCommandSpec* sub = BAASCliRegistry::find_subcommand(*cmd, args[2]);
            if (sub == nullptr) {
                return make_error(cmd, cmd->cli_error_exit_code,
                                  "Unknown subcommand for " + std::string(cmd->full_path),
                                  shimmed.legacy_invocation, shimmed.legacy_source);
            }
            cmd = sub;
            first_opt = 3;
        }

        return bind_spec_args(*cmd, args, first_opt, program_name, false,
                              shimmed.legacy_invocation, shimmed.legacy_source);
    } catch (...) {
        return make_error(nullptr, 2, "Internal CLI parse error", false, {});
    }
}

BAASCliParseResult baas_cli_parse_os(int argc, char** argv, std::string_view program_name) noexcept
{
    const BAASCliArgCollectResult collected = baas_collect_utf8_args(argc, argv);
    if (!collected.ok) {
        return make_error(nullptr, 2, collected.error_message, false, {});
    }
    return baas_cli_parse(collected.args, program_name);
}

void baas_bind_project_dir_options(const BAASCliParseResult& parsed, BAASProjectDirOptions& out)
{
    out = {};
    out.project_dir = parsed.string_value("--project-dir");
}

void baas_bind_json_output_options(const BAASCliParseResult& parsed, BAASJsonOutputOptions& out)
{
    out = {};
    out.json = parsed.flag_value("--json");
}

void baas_bind_logging_options(const BAASCliParseResult& parsed, BAASLoggingOptions& out)
{
    out = {};
    out.has_log_mode = parsed.has_option("--log-mode");
    out.has_log_format = parsed.has_option("--log-format");
    out.has_log_dir = parsed.has_option("--log-dir");
    out.has_log_level = parsed.has_option("--log-level");
    out.log_mode = parsed.string_value("--log-mode", "stderr");
    out.log_format = parsed.string_value("--log-format", "text");
    out.log_dir = parsed.string_value("--log-dir");
    out.log_level = parsed.string_value("--log-level", "info");
}

void baas_bind_supervision_options(const BAASCliParseResult& parsed, BAASSupervisionOptions& out)
{
    out = {};
    out.has_parent_pid = parsed.has_option("--parent-pid");
    out.parent_pid = static_cast<int>(parsed.i64_value("--parent-pid", 0));
}

bool baas_bind_control_handle_options(
        const BAASCliParseResult& parsed,
        BAASControlHandleOptions& out,
        std::string& error
)
{
    out = {};
    out.has_control_in_handle = parsed.has_option("--control-in-handle");
    out.has_control_out_handle = parsed.has_option("--control-out-handle");
    out.has_control_in_fd = parsed.has_option("--control-in-fd");
    out.has_control_out_fd = parsed.has_option("--control-out-fd");
    out.has_control_mode = parsed.has_option("--control-mode");
    out.control_in_handle = parsed.u64_value("--control-in-handle", 0);
    out.control_out_handle = parsed.u64_value("--control-out-handle", 0);
    out.control_in_fd = static_cast<int>(parsed.i64_value("--control-in-fd", -1));
    out.control_out_fd = static_cast<int>(parsed.i64_value("--control-out-fd", -1));

    const bool any_handle = out.has_control_in_handle || out.has_control_out_handle;
    const bool any_fd = out.has_control_in_fd || out.has_control_out_fd;
    if (any_handle && any_fd) {
        error = "Control handles and control fds cannot be combined";
        return false;
    }
    if (out.has_control_in_handle != out.has_control_out_handle) {
        error = "Both --control-in-handle and --control-out-handle must be provided together";
        return false;
    }
    if (out.has_control_in_fd != out.has_control_out_fd) {
        error = "Both --control-in-fd and --control-out-fd must be provided together";
        return false;
    }

    const bool has_handles = out.has_control_in_handle && out.has_control_out_handle;
    const bool has_fds = out.has_control_in_fd && out.has_control_out_fd;
    out.control_mode = out.has_control_mode
            ? parsed.string_value("--control-mode", "legacy_v1_stdio")
            : ((has_handles || has_fds) ? "inherited_handles" : "legacy_v1_stdio");

    if (has_handles && out.control_in_handle == out.control_out_handle) {
        error = "Control input and output handles must be distinct";
        return false;
    }
    if (has_fds && out.control_in_fd == out.control_out_fd) {
        error = "Control input and output fds must be distinct";
        return false;
    }
    if (out.control_mode == "inherited_handles" && !has_handles && !has_fds) {
        error = "Control mode inherited_handles requires a handle or fd pair";
        return false;
    }
    if (out.control_mode != "inherited_handles" && (has_handles || has_fds)) {
        error = "Control handles or fds cannot be combined with stdio control mode";
        return false;
    }
    return true;
}

bool baas_validate_control_handle_options(const BAASCliParseResult& parsed, std::string& error)
{
    BAASControlHandleOptions ignored;
    return baas_bind_control_handle_options(parsed, ignored, error);
}

void baas_bind_ocr_client_options(const BAASCliParseResult& parsed, BAASOcrClientOptions& out)
{
    out = {};
    out.ocr_server = parsed.string_value("--ocr-server");
    out.server_url = parsed.string_value("--server-url");
    out.runtime_file = parsed.string_value("--runtime-file");
}

BAAS_NAMESPACE_END
