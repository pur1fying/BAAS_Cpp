#include "cli/BAASCliCore.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstdint>
#include <system_error>

#include "cli/BAASCliCommands.h"
#include "cli/BAASCliHelpFormatter.h"
#include "cli/BAASCliInfoVersion.h"

BAAS_NAMESPACE_BEGIN

namespace {

constexpr std::array<std::string_view, 2> kSharedHostCapabilities = {"log.jsonl.v1", "host.control_rpc.v1"};

enum class TokenKind : std::uint8_t { END = 0, LONG_OPTION = 1, SHORT_OPTION = 2, POSITIONAL = 3 };

struct Token {
    TokenKind kind = TokenKind::END;
    std::string_view name;
    std::string_view inline_value;
    bool has_inline_value = false;
    bool attached_short = false;
};

struct ExclusiveScan {
    std::size_t mcp_count = 0;
    std::size_t check_count = 0;
    bool mcp_has_eq = false;
    bool check_has_eq = false;
    [[nodiscard]] std::size_t total() const noexcept { return mcp_count + check_count; }
};

std::size_t single_utf8_char_len(std::string_view s, std::size_t offset) noexcept
{
    if (offset >= s.size()) {
        return 0;
    }
    const auto b0 = static_cast<std::uint8_t>(s[offset]);
    const std::size_t len = (b0 >= 0xF0u) ? 4u : ((b0 >= 0xE0u) ? 3u : ((b0 >= 0xC2u) ? 2u : 1u));
    return (std::min)(len, s.size() - offset);
}

Token next_token(std::span<const std::string> args, std::size_t& index, bool& after_dd) noexcept
{
    while (index < args.size()) {
        const std::string_view raw(args[index++]);
        if (!after_dd && raw == "--") {
            after_dd = true;
            continue;
        }
        if (after_dd) {
            return {TokenKind::POSITIONAL, raw, {}, false, false};
        }
        if (raw.size() >= 2 && raw[0] == '-' && raw[1] == '-') {
            const std::size_t eq = raw.find('=');
            const bool has_eq = (eq != std::string_view::npos);
            return {TokenKind::LONG_OPTION, has_eq ? raw.substr(0, eq) : raw,
                    has_eq ? raw.substr(eq + 1) : std::string_view{}, has_eq, false};
        }
        if (raw.size() >= 2 && raw[0] == '-' && !(raw[1] >= '0' && raw[1] <= '9')) {
            if (raw[1] == '=') {
                return {TokenKind::SHORT_OPTION, raw.substr(0, 1), raw.substr(2), true, false};
            }
            const std::size_t slen = 1 + single_utf8_char_len(raw, 1);
            if (raw.size() == slen) {
                return {TokenKind::SHORT_OPTION, raw, {}, false, false};
            }
            if (raw[slen] == '=') {
                return {TokenKind::SHORT_OPTION, raw.substr(0, slen), raw.substr(slen + 1), true, false};
            }
            // Zero-echo: truncate attached short option payload (-t<SECRET>, -h<SECRET>).
            return {TokenKind::SHORT_OPTION, raw.substr(0, slen), {}, false, true};
        }
        return {TokenKind::POSITIONAL, raw, {}, false, false};
    }
    return {};
}

bool take_token_value(
        std::span<const std::string> args,
        std::size_t& index,
        bool after_dd,
        const Token& tok,
        std::string_view& out
) noexcept
{
    if (tok.has_inline_value) {
        out = tok.inline_value;
        return true;
    }
    if (index >= args.size() || (!after_dd && std::string_view(args[index]).starts_with("--"))) {
        out = {};
        return false;
    }
    out = args[index++];
    return true;
}

ExclusiveScan scan_exclusive_flags(std::span<const std::string> args, std::size_t start) noexcept
{
    ExclusiveScan scan;
    for (std::size_t i = start; i < args.size(); ++i) {
        const std::string_view arg(args[i]);
        if (arg == "--") {
            break;
        }
        if (arg == "--mcp") {
            ++scan.mcp_count;
        } else if (arg.starts_with("--mcp=")) {
            ++scan.mcp_count;
            scan.mcp_has_eq = true;
        } else if (arg == "--check") {
            ++scan.check_count;
        } else if (arg.starts_with("--check=")) {
            ++scan.check_count;
            scan.check_has_eq = true;
        }
    }
    return scan;
}

const BAASCliBoundEntry* find_entry(const std::vector<BAASCliBoundEntry>& values, std::string_view key) noexcept
{
    for (const BAASCliBoundEntry& entry : values) {
        if (entry.key == key) {
            return &entry;
        }
    }
    return nullptr;
}

template <typename T>
T get_value_or(const std::vector<BAASCliBoundEntry>& values, std::string_view key, T fallback) noexcept
{
    if (const BAASCliBoundEntry* entry = find_entry(values, key)) {
        if (const auto* val = std::get_if<T>(&entry->value)) {
            return *val;
        }
    }
    return fallback;
}

const BAASCliOptionSpec* find_option_spec(const BAASCliCommandSpec& spec, const Token& tok) noexcept
{
    if (tok.kind != TokenKind::LONG_OPTION) {
        return nullptr;
    }
    for (const BAASCliOptionSpec& opt : spec.options) {
        if (opt.long_name == tok.name) {
            return &opt;
        }
    }
    return nullptr;
}

const BAASCliCommandSpec* find_root_command(std::string_view token) noexcept
{
    for (const auto& ref : baas_cli_root_commands()) {
        if (ref.get().name == token) {
            return &ref.get();
        }
    }
    return nullptr;
}

BAASCliParseResult make_error(std::string_view cmd_id, int code, std::string msg, bool legacy)
{
    BAASCliParseResult res;
    res.status = BAASCliParseStatus::ERR;
    res.command_id = std::string(cmd_id);
    res.legacy_invocation = legacy;
    res.exit_code = code;
    res.error_message = std::move(msg);
    return res;
}

BAASCliParseResult make_collect_error(const BAASCliArgCollectResult& c)
{
    if (c.failed_command_hint == "mcp") {
        return make_error("mcp", 1, c.error_message, false);
    }
    if (c.failed_command_hint == "check") {
        return make_error("check", 1, c.error_message, false);
    }
    return make_error({}, 2, c.error_message, false);
}

bool bind_typed_value(const BAASCliOptionSpec& opt, std::string_view raw, BAASCliValue& out, std::string& error)
{
    const std::string key(opt.long_name);
    if (opt.kind == BAASCliOptionKind::STRING) {
        out = std::string(raw);
        return true;
    }
    if (opt.kind == BAASCliOptionKind::ENUM) {
        if (std::find(opt.allowed_values.begin(), opt.allowed_values.end(), raw) == opt.allowed_values.end()) {
            std::string allowed;
            for (std::size_t i = 0; i < opt.allowed_values.size(); ++i) {
                if (i > 0) {
                    allowed.push_back('|');
                }
                allowed.append(opt.allowed_values[i]);
            }
            error = "Invalid value for " + key + " (expected: " + allowed + ")";
            return false;
        }
        out = std::string(raw);
        return true;
    }
    const char* begin = raw.data();
    const char* end = begin + raw.size();
    if (opt.kind == BAASCliOptionKind::INT64) {
        if (opt.min_i64 >= 0 && !raw.empty() && raw.front() == '-') {
            error = "Invalid integer value for " + key;
            return false;
        }
        std::int64_t num = 0;
        const auto [ptr, ec] = std::from_chars(begin, end, num);
        if (ec != std::errc{} || ptr != end || (num == 0 && !raw.empty() && raw.front() == '-') ||
            num < opt.min_i64 || num > opt.max_i64) {
            error = "Invalid integer value for " + key;
            return false;
        }
        out = num;
        return true;
    }
    std::uint64_t num = 0;
    const auto [ptr, ec] = std::from_chars(begin, end, num);
    if (ec != std::errc{} || ptr != end || num < opt.min_u64 || num > opt.max_u64) {
        error = "Invalid unsigned integer value for " + key;
        return false;
    }
    out = num;
    return true;
}

bool validate_post_bind_rules(const BAASCliCommandSpec& spec, const BAASCliParseResult& result, std::string& error)
{
    for (const BAASCliOptionSpec& opt : spec.options) {
        const bool present = result.has_option(opt.long_name);
        if (opt.required && !present) {
            error = "Missing required option: " + std::string(opt.long_name);
            return false;
        }
        if (!present) {
            continue;
        }
        for (const std::string_view excl : opt.excludes) {
            if (result.has_option(excl)) {
                error = "Conflicting options: " + std::string(opt.long_name) + " cannot be used with " + std::string(excl);
                return false;
            }
        }
        for (const std::string_view need : opt.needs) {
            if (!result.has_option(need)) {
                error = "Option " + std::string(opt.long_name) + " requires " + std::string(need);
                return false;
            }
        }
    }

    if (spec.positionals.max_count > 0) {
        std::string_view active_excl;
        for (const std::string_view excl : spec.positionals.excludes_options) {
            if (result.has_option(excl)) {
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
                    : std::string(spec.positionals.excludes_options.front()) + " or " + std::string(spec.positionals.name);
            error = "Specify exactly one of " + alt;
            return false;
        }
        if (active_excl.empty() && result.positionals.size() < spec.positionals.min_count) {
            error = "Missing required positional argument: " + std::string(spec.positionals.name);
            return false;
        }
    }

    return spec.validate_fn == nullptr || spec.validate_fn(result, error);
}

BAASCliParseResult bind_spec_args(
        const BAASCliCommandSpec& spec,
        std::span<const std::string> args,
        std::size_t first_arg_index,
        std::string_view program_name,
        bool omit_command_path,
        bool legacy,
        std::string_view ignored_legacy_flag
)
{
    auto fail = [&](std::string msg) {
        return make_error(spec.id, spec.cli_error_exit_code, std::move(msg), legacy);
    };

    BAASCliParseResult result;
    result.command_id = std::string(spec.id);
    result.legacy_invocation = legacy;
    result.values.reserve((std::min)(spec.options.size(), std::size_t{8}));

    std::size_t index = (std::min)(first_arg_index, args.size());
    bool after_dd = false;
    bool seen_legacy = false;
    while (true) {
        const Token tok = next_token(args, index, after_dd);
        if (tok.kind == TokenKind::END) {
            break;
        }
        if (tok.kind == TokenKind::POSITIONAL) {
            if (spec.positionals.max_count == 0) {
                return fail("Unexpected positional argument");
            }
            if (tok.name.empty()) {
                return fail("Empty positional argument: " + std::string(spec.positionals.name));
            }
            if (result.positionals.size() >= spec.positionals.max_count) {
                return fail("Too many positional arguments");
            }
            result.positionals.emplace_back(tok.name);
            continue;
        }
        if (!tok.attached_short && (tok.name == "--help" || tok.name == "-h")) {
            if (tok.has_inline_value) {
                return fail("Flag option does not accept a value: --help");
            }
            result.status = BAASCliParseStatus::HELP;
            result.help_text = BAASCliHelpFormatter::format_command_help(spec, program_name, omit_command_path);
            return result;
        }
        if (!ignored_legacy_flag.empty() && tok.kind == TokenKind::LONG_OPTION && tok.name == ignored_legacy_flag) {
            if (tok.has_inline_value) {
                return fail("Flag option does not accept a value: " + std::string(ignored_legacy_flag));
            }
            if (seen_legacy) {
                return fail("Exclusive mode conflict");
            }
            seen_legacy = true;
            continue;
        }

        const BAASCliOptionSpec* opt = find_option_spec(spec, tok);
        if (opt == nullptr) {
            return fail("Unsupported option: " + std::string(tok.name));
        }
        if (result.has_option(opt->long_name)) {
            return fail("Duplicate option: " + std::string(opt->long_name));
        }
        if (opt->kind == BAASCliOptionKind::FLAG) {
            if (tok.has_inline_value) {
                return fail("Flag option does not accept a value: " + std::string(opt->long_name));
            }
            result.values.push_back({opt->long_name, true});
            continue;
        }
        std::string_view raw_val;
        if (!take_token_value(args, index, after_dd, tok, raw_val) || raw_val.empty()) {
            return fail("Missing value for " + std::string(opt->long_name));
        }
        BAASCliValue bound;
        std::string err;
        if (!bind_typed_value(*opt, raw_val, bound, err)) {
            return fail(std::move(err));
        }
        result.values.push_back({opt->long_name, std::move(bound)});
    }

    std::string post_err;
    if (!validate_post_bind_rules(spec, result, post_err)) {
        return fail(std::move(post_err));
    }
    return result;
}

void append_unique(std::vector<std::string_view>& dest, std::string_view value)
{
    if (std::find(dest.begin(), dest.end(), value) == dest.end()) {
        dest.push_back(value);
    }
}

void walk_specs(
        const BAASCliCommandSpec& spec,
        std::vector<std::string_view>* caps,
        std::vector<std::string_view>* leaves
)
{
    if (caps != nullptr) {
        for (const std::string_view cap : spec.capabilities) {
            append_unique(*caps, cap);
        }
    }
    if (leaves != nullptr && !spec.is_group()) {
        leaves->push_back(spec.full_path);
    }
    for (const BAASCliCommandSpec& sub : spec.subcommands) {
        walk_specs(sub, caps, leaves);
    }
}

} // namespace

bool BAASCliParseResult::has_option(std::string_view long_name) const noexcept
{
    return find_entry(values, long_name) != nullptr;
}

std::string BAASCliParseResult::string_value(std::string_view long_name, std::string_view fallback) const
{
    if (const BAASCliBoundEntry* e = find_entry(values, long_name)) {
        if (const auto* s = std::get_if<std::string>(&e->value)) {
            return *s;
        }
    }
    return std::string(fallback);
}

std::int64_t BAASCliParseResult::i64_value(std::string_view long_name, std::int64_t fallback) const noexcept
{
    return get_value_or<std::int64_t>(values, long_name, fallback);
}

std::uint64_t BAASCliParseResult::u64_value(std::string_view long_name, std::uint64_t fallback) const noexcept
{
    return get_value_or<std::uint64_t>(values, long_name, fallback);
}

bool BAASCliParseResult::flag_value(std::string_view long_name) const noexcept
{
    return get_value_or<bool>(values, long_name, false);
}

std::span<const std::reference_wrapper<const BAASCliCommandSpec>> baas_cli_root_commands() noexcept
{
    static const std::array<std::reference_wrapper<const BAASCliCommandSpec>, 6> kRoots = {
        std::cref(baas_version_command_spec()),
        std::cref(baas_info_command_spec()),
        std::cref(baas_check_command_spec()),
        std::cref(baas_fight_command_spec()),
        std::cref(baas_ocr_group_command_spec()),
        std::cref(baas_mcp_command_spec())
    };
    return kRoots;
}

std::vector<std::string_view> baas_cli_collect_capabilities()
{
    std::vector<std::string_view> out;
    out.reserve(16);
    for (const auto& ref : baas_cli_root_commands()) {
        walk_specs(ref.get(), &out, nullptr);
    }
    for (const std::string_view cap : kSharedHostCapabilities) {
        append_unique(out, cap);
    }
    return out;
}

std::vector<std::string_view> baas_cli_collect_leaf_command_paths()
{
    std::vector<std::string_view> out;
    out.reserve(8);
    for (const auto& ref : baas_cli_root_commands()) {
        walk_specs(ref.get(), nullptr, &out);
    }
    return out;
}

BAASCliParseResult baas_cli_parse_for_spec(
        const BAASCliCommandSpec& spec,
        const std::vector<std::string>& utf8_args,
        std::size_t first_arg_index,
        std::string_view program_name,
        bool omit_command_path,
        std::string_view ignored_legacy_flag
) noexcept
{
    try {
        const BAASCliArgCollectResult validated = baas_collect_utf8_args_from_utf8(utf8_args);
        if (!validated.ok) {
            return make_error(spec.id, spec.cli_error_exit_code, validated.error_message, false);
        }
        return bind_spec_args(spec, validated.args, first_arg_index, program_name, omit_command_path, false, ignored_legacy_flag);
    } catch (...) {
        return make_error(spec.id, spec.cli_error_exit_code, "Internal CLI parse error", false);
    }
}

BAASCliParseResult baas_cli_parse(const std::vector<std::string>& utf8_args, std::string_view program_name) noexcept
{
    try {
        const BAASCliArgCollectResult validated = baas_collect_utf8_args_from_utf8(utf8_args);
        if (!validated.ok) {
            return make_collect_error(validated);
        }
        const std::span<const std::string> args(validated.args);
        if (args.size() <= 1 || args[1] == "--help" || args[1] == "-h") {
            BAASCliParseResult help_res;
            help_res.status = BAASCliParseStatus::HELP;
            help_res.help_text = BAASCliHelpFormatter::format_root_help(program_name);
            return help_res;
        }

        const std::string_view first(args[1]);
        if (first.starts_with("--help=") || first.starts_with("-h=")) {
            return make_error({}, 2, "Flag option does not accept a value: --help", false);
        }
        if (first == "-V" || first == "--version") {
            if (scan_exclusive_flags(args, 2).total() > 0) {
                return make_error("version", 2, "Exclusive mode conflict", true);
            }
            return bind_spec_args(baas_version_command_spec(), args, 2, program_name, false, true, {});
        }
        if (first.starts_with("--version=") || first.starts_with("-V=")) {
            const std::string flag = first.starts_with("--version=") ? "--version" : "-V";
            return make_error("version", 2, "Flag option does not accept a value: " + flag, true);
        }

        if (const BAASCliCommandSpec* cmd = find_root_command(first)) {
            if (scan_exclusive_flags(args, 2).total() > 0) {
                return make_error(cmd->id, cmd->cli_error_exit_code, "Exclusive mode conflict", false);
            }
            if (!cmd->is_group()) {
                return bind_spec_args(*cmd, args, 2, program_name, false, false, {});
            }
            if (args.size() <= 2) {
                return make_error(cmd->id, cmd->cli_error_exit_code, "Missing subcommand for " + std::string(cmd->full_path), false);
            }
            const std::string_view sub_tok(args[2]);
            if (sub_tok == "--help" || sub_tok == "-h") {
                BAASCliParseResult help_res;
                help_res.status = BAASCliParseStatus::HELP;
                help_res.command_id = std::string(cmd->id);
                help_res.help_text = BAASCliHelpFormatter::format_group_help(*cmd, program_name);
                return help_res;
            }
            if (sub_tok.starts_with("--help=") || sub_tok.starts_with("-h=")) {
                return make_error(cmd->id, cmd->cli_error_exit_code, "Flag option does not accept a value: --help", false);
            }
            for (const BAASCliCommandSpec& sub : cmd->subcommands) {
                if (sub.name == sub_tok) {
                    return bind_spec_args(sub, args, 3, program_name, false, false, {});
                }
            }
            return make_error(cmd->id, cmd->cli_error_exit_code, "Unknown subcommand for " + std::string(cmd->full_path), false);
        }

        if (first.starts_with("--") && first != "--") {
            const ExclusiveScan scan = scan_exclusive_flags(args, 1);
            if (scan.total() > 1) {
                return make_error(scan.mcp_count > 0 ? "mcp" : "check", 1, "Exclusive mode conflict", true);
            }
            if (scan.mcp_count == 1) {
                if (scan.mcp_has_eq) {
                    return make_error("mcp", 1, "Flag option does not accept a value: --mcp", true);
                }
                return bind_spec_args(baas_mcp_command_spec(), args, 1, program_name, false, true, "--mcp");
            }
            if (scan.check_count == 1) {
                if (scan.check_has_eq) {
                    return make_error("check", 1, "Flag option does not accept a value: --check", true);
                }
                return bind_spec_args(baas_check_command_spec(), args, 1, program_name, false, true, "--check");
            }
            return bind_spec_args(baas_fight_command_spec(), args, 1, program_name, false, true, {});
        }

        return make_error({}, 2, "Unknown command", false);
    } catch (...) {
        return make_error({}, 2, "Internal CLI parse error", false);
    }
}

BAASCliParseResult baas_cli_parse_os(int argc, char** argv, std::string_view program_name) noexcept
{
    const BAASCliArgCollectResult collected = baas_collect_utf8_args(argc, argv);
    if (!collected.ok) {
        return make_collect_error(collected);
    }
    return baas_cli_parse(collected.args, program_name);
}

bool baas_bind_control_handle_options(
        const BAASCliParseResult& parsed,
        BAASControlHandleOptions& out,
        std::string& error
)
{
    out = {};
    const bool has_in_h = parsed.has_option("--control-in-handle");
    const bool has_out_h = parsed.has_option("--control-out-handle");
    const bool has_in_fd = parsed.has_option("--control-in-fd");
    const bool has_out_fd = parsed.has_option("--control-out-fd");
    const bool any_h = has_in_h || has_out_h;
    const bool any_fd = has_in_fd || has_out_fd;

    if (any_h && any_fd) {
        error = "Control handles and control fds cannot be combined";
        return false;
    }
#ifdef _WIN32
    if (any_fd) {
        error = "POSIX --control-*-fd options are not supported on Windows; use --control-*-handle";
        return false;
    }
#else
    if (any_h) {
        error = "Windows --control-*-handle options are not supported on POSIX; use --control-*-fd";
        return false;
    }
#endif
    if (has_in_h != has_out_h) {
        error = "Both --control-in-handle and --control-out-handle must be provided together";
        return false;
    }
    if (has_in_fd != has_out_fd) {
        error = "Both --control-in-fd and --control-out-fd must be provided together";
        return false;
    }

    out.control_in_handle = parsed.u64_value("--control-in-handle", 0);
    out.control_out_handle = parsed.u64_value("--control-out-handle", 0);
    out.control_in_fd = static_cast<int>(parsed.i64_value("--control-in-fd", -1));
    out.control_out_fd = static_cast<int>(parsed.i64_value("--control-out-fd", -1));

    const bool has_h = has_in_h && has_out_h;
    const bool has_fd = has_in_fd && has_out_fd;
    out.control_mode = parsed.has_option("--control-mode")
            ? parsed.string_value("--control-mode", "legacy_v1_stdio")
            : ((has_h || has_fd) ? "inherited_handles" : "legacy_v1_stdio");

    if (has_h) {
        if (out.control_in_handle == 0 || out.control_in_handle > kBAASMaxControlHandle ||
            out.control_out_handle == 0 || out.control_out_handle > kBAASMaxControlHandle) {
            error = "Control handle value is out of valid range";
            return false;
        }
        if (out.control_in_handle == out.control_out_handle) {
            error = "Control input and output handles must be distinct";
            return false;
        }
    }
    if (has_fd && out.control_in_fd == out.control_out_fd) {
        error = "Control input and output fds must be distinct";
        return false;
    }
    if (out.control_mode == "inherited_handles" && !has_h && !has_fd) {
        error = "Control mode inherited_handles requires a handle or fd pair";
        return false;
    }
    if (out.control_mode != "inherited_handles" && (has_h || has_fd)) {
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

BAAS_NAMESPACE_END
