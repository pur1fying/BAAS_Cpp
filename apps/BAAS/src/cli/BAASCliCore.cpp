#include "cli/BAASCliCore.h"

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <limits>
#include <memory>
#include <system_error>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <shellapi.h>
#elif defined(__APPLE__)
#include <mach-o/dyld.h>
#endif

#include "cli/BAASCliHelpFormatter.h"
#include "cli/BAASCliLegacyShim.h"
#include "cli/BAASCliLexer.h"
#include "cli/BAASCliRegistry.h"

BAAS_NAMESPACE_BEGIN

namespace {

constexpr std::string_view kReplacementCharUtf8 = "\xEF\xBF\xBD";

constexpr bool is_utf8_cont(std::uint8_t b) noexcept
{
    return (b & 0xC0u) == 0x80u;
}

// Single RFC 3629 step validator; returns sequence length (1..4) or 0 on error.
std::size_t check_utf8_seq(
        std::string_view input,
        std::size_t i,
        BAASCliUtfResult& err
) noexcept
{
    const std::size_t n = input.size();
    const auto b0 = static_cast<std::uint8_t>(input[i]);
    if (b0 <= 0x7Fu) {
        return 1;
    }
    if (b0 <= 0xBFu) {
        err = {false, i, "TOO_LONG"};
        return 0;
    }
    if (b0 <= 0xC1u) {
        err = {false, i, "OVERLONG"};
        return 0;
    }
    const std::size_t len = (b0 <= 0xDFu) ? 2u : ((b0 <= 0xEFu) ? 3u : ((b0 <= 0xF4u) ? 4u : 0u));
    if (len == 0) {
        err = {false, i, "TOO_LARGE"};
        return 0;
    }
    if (i + 1 >= n) {
        err = {false, i, "TOO_SHORT"};
        return 0;
    }
    const auto b1 = static_cast<std::uint8_t>(input[i + 1]);
    if (len == 3) {
        if (b0 == 0xE0u && b1 >= 0x80u && b1 < 0xA0u) {
            err = {false, i, "OVERLONG"};
            return 0;
        }
        if (b0 == 0xEDu && b1 >= 0xA0u && b1 <= 0xBFu) {
            err = {false, i, "SURROGATE"};
            return 0;
        }
    } else if (len == 4) {
        if (b0 == 0xF0u && b1 >= 0x80u && b1 < 0x90u) {
            err = {false, i, "OVERLONG"};
            return 0;
        }
        if (b0 == 0xF4u && b1 >= 0x90u && b1 <= 0xBFu) {
            err = {false, i, "TOO_LARGE"};
            return 0;
        }
    }
    if (!is_utf8_cont(b1)) {
        err = {false, i + 1, "HEADER_BITS"};
        return 0;
    }
    for (std::size_t k = 2; k < len; ++k) {
        if (i + k >= n) {
            err = {false, i, "TOO_SHORT"};
            return 0;
        }
        if (!is_utf8_cont(static_cast<std::uint8_t>(input[i + k]))) {
            err = {false, i + k, "HEADER_BITS"};
            return 0;
        }
    }
    return len;
}

void append_codepoint_utf8(std::uint32_t cp, std::string& out)
{
    if (cp <= 0x7Fu) {
        out.push_back(static_cast<char>(cp));
    } else if (cp <= 0x7FFu) {
        out.push_back(static_cast<char>(0xC0u | (cp >> 6u)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else if (cp <= 0xFFFFu) {
        out.push_back(static_cast<char>(0xE0u | (cp >> 12u)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6u) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else {
        out.push_back(static_cast<char>(0xF0u | (cp >> 18u)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 12u) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6u) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    }
}

#ifndef _WIN32
std::string sanitize_utf8_scalar(std::string_view input)
{
    std::string out;
    out.reserve(input.size() + 8);
    BAASCliUtfResult ignored;
    for (std::size_t i = 0; i < input.size();) {
        const std::size_t len = check_utf8_seq(input, i, ignored);
        if (len > 0) {
            out.append(input.data() + i, len);
            i += len;
        } else {
            out.append(kReplacementCharUtf8);
            ++i;
        }
    }
    return out;
}
#endif

BAASCliUtfResult transcode_utf16_scalar(
        std::u16string_view input,
        std::string& out,
        bool replace_invalid
)
{
    out.clear();
    out.reserve(input.size() * 2);
    for (std::size_t i = 0; i < input.size(); ++i) {
        const std::uint32_t unit = static_cast<std::uint32_t>(input[i]);
        if (unit >= 0xD800u && unit <= 0xDBFFu) {
            if (i + 1 < input.size()) {
                const std::uint32_t low = static_cast<std::uint32_t>(input[i + 1]);
                if (low >= 0xDC00u && low <= 0xDFFFu) {
                    const std::uint32_t cp = 0x10000u + (((unit - 0xD800u) << 10u) | (low - 0xDC00u));
                    append_codepoint_utf8(cp, out);
                    ++i;
                    continue;
                }
            }
            if (!replace_invalid) {
                out.clear();
                return BAASCliUtfResult{false, i, "SURROGATE"};
            }
            out.append(kReplacementCharUtf8);
            continue;
        }
        if (unit >= 0xDC00u && unit <= 0xDFFFu) {
            if (!replace_invalid) {
                out.clear();
                return BAASCliUtfResult{false, i, "SURROGATE"};
            }
            out.append(kReplacementCharUtf8);
            continue;
        }
        append_codepoint_utf8(unit, out);
    }
    return BAASCliUtfResult{true, 0, "SUCCESS"};
}

#ifdef _WIN32
struct LocalFreeDeleter {
    void operator()(LPWSTR* ptr) const noexcept
    {
        if (ptr != nullptr) {
            LocalFree(ptr);
        }
    }
};
#endif

std::filesystem::path current_executable_path()
{
#ifdef _WIN32
    std::vector<wchar_t> buffer(32768);
    const DWORD size = GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
    if (size > 0 && size < buffer.size()) {
        return std::filesystem::path(std::wstring(buffer.data(), size));
    }
#elif defined(__APPLE__)
    std::uint32_t size = 0;
    _NSGetExecutablePath(nullptr, &size);
    std::vector<char> buffer(size);
    if (_NSGetExecutablePath(buffer.data(), &size) == 0) {
        std::error_code ec;
        const auto canonical = std::filesystem::canonical(buffer.data(), ec);
        if (!ec) {
            return canonical;
        }
    }
#else
    std::error_code ec;
    const auto path = std::filesystem::read_symlink("/proc/self/exe", ec);
    if (!ec) {
        return path;
    }
#endif
    return {};
}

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

BAASCliUtfResult baas_cli_validate_utf8(std::string_view input) noexcept
{
    BAASCliUtfResult err;
    for (std::size_t i = 0; i < input.size();) {
        const std::size_t len = check_utf8_seq(input, i, err);
        if (len == 0) {
            return err;
        }
        i += len;
    }
    return BAASCliUtfResult{true, 0, "SUCCESS"};
}

BAASCliUtfResult baas_cli_utf16_to_utf8(std::u16string_view input, std::string& out)
{
    out.clear();
    if (input.empty()) {
        return BAASCliUtfResult{true, 0, "SUCCESS"};
    }
    for (std::size_t i = 0; i < input.size(); ++i) {
        const std::uint32_t unit = static_cast<std::uint32_t>(input[i]);
        if (unit >= 0xD800u && unit <= 0xDBFFu) {
            if (i + 1 >= input.size() || input[i + 1] < 0xDC00u || input[i + 1] > 0xDFFFu) {
                return BAASCliUtfResult{false, i, "SURROGATE"};
            }
            ++i;
        } else if (unit >= 0xDC00u && unit <= 0xDFFFu) {
            return BAASCliUtfResult{false, i, "SURROGATE"};
        }
    }
#ifdef _WIN32
    static_assert(sizeof(wchar_t) == sizeof(char16_t), "Win32 wchar_t must be UTF-16");
    if (input.size() <= static_cast<std::size_t>((std::numeric_limits<int>::max)())) {
        const auto* wide = reinterpret_cast<const wchar_t*>(input.data());
        const int src_len = static_cast<int>(input.size());
        const int needed = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide, src_len, nullptr, 0, nullptr, nullptr);
        if (needed <= 0) {
            return BAASCliUtfResult{false, 0, "SURROGATE"};
        }
        out.resize(static_cast<std::size_t>(needed));
        if (WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide, src_len, out.data(), needed, nullptr, nullptr) != needed) {
            out.clear();
            return BAASCliUtfResult{false, 0, "SURROGATE"};
        }
        return BAASCliUtfResult{true, 0, "SUCCESS"};
    }
#endif
    return transcode_utf16_scalar(input, out, false);
}

bool baas_cli_try_utf8_to_path(std::string_view utf8, std::filesystem::path& out)
{
    out.clear();
    if (utf8.empty()) {
        return true;
    }
    if (!baas_cli_validate_utf8(utf8).ok) {
        return false;
    }
#ifdef _WIN32
    if (utf8.size() > static_cast<std::size_t>((std::numeric_limits<int>::max)())) {
        return false;
    }
    const int src_len = static_cast<int>(utf8.size());
    const int wide_len = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(), src_len, nullptr, 0);
    if (wide_len <= 0) {
        return false;
    }
    std::wstring wide(static_cast<std::size_t>(wide_len), L'\0');
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(), src_len, wide.data(), wide_len) != wide_len) {
        return false;
    }
    out = std::filesystem::path(std::move(wide));
    return true;
#else
    out = std::filesystem::path(std::string(utf8));
    return true;
#endif
}

std::string baas_cli_path_to_utf8(const std::filesystem::path& path)
{
    const auto& native = path.native();
    if (native.empty()) {
        return {};
    }
#ifdef _WIN32
    const std::u16string u16(native.begin(), native.end());
    std::string out;
    if (baas_cli_utf16_to_utf8(u16, out).ok) {
        return out;
    }
    (void)transcode_utf16_scalar(u16, out, true);
    return out;
#else
    return sanitize_utf8_scalar(native);
#endif
}

std::filesystem::path baas_cli_resolve_project_dir(const std::filesystem::path& explicit_dir)
{
    if (!explicit_dir.empty()) {
        std::error_code ec;
        const auto abs_dir = std::filesystem::absolute(explicit_dir, ec);
        return (ec ? explicit_dir : abs_dir).lexically_normal();
    }
    const std::filesystem::path exe_dir = current_executable_path().parent_path();
    std::error_code ec;
    if (!exe_dir.empty() && std::filesystem::is_regular_file(exe_dir / "resource" / "static.json", ec)) {
        return exe_dir;
    }
    return std::filesystem::current_path();
}

BAASCliArgCollectResult baas_collect_utf8_args_from_utf8(const std::vector<std::string>& raw_args) noexcept
{
    BAASCliArgCollectResult out;
    try {
        out.args.reserve(raw_args.size());
        for (std::size_t i = 0; i < raw_args.size(); ++i) {
            const BAASCliUtfResult check = baas_cli_validate_utf8(raw_args[i]);
            if (!check.ok) {
                out.ok = false;
                out.args.clear();
                out.failed_arg_index = i;
                out.error_message = "Invalid UTF-8 in argument #" + std::to_string(i) +
                                    " at offset " + std::to_string(check.error_offset) +
                                    " (" + check.error_code + ")";
                return out;
            }
            out.args.push_back(raw_args[i]);
        }
    } catch (...) {
        out.ok = false;
        out.args.clear();
        out.error_message = "Failed to collect UTF-8 command-line arguments";
    }
    return out;
}

BAASCliArgCollectResult baas_collect_utf8_args_from_utf16(const std::vector<std::u16string>& wide_args) noexcept
{
    BAASCliArgCollectResult out;
    try {
        out.args.reserve(wide_args.size());
        for (std::size_t i = 0; i < wide_args.size(); ++i) {
            std::string converted;
            const BAASCliUtfResult check = baas_cli_utf16_to_utf8(wide_args[i], converted);
            if (!check.ok) {
                out.ok = false;
                out.args.clear();
                out.failed_arg_index = i;
                out.error_message = "Invalid UTF-16 in argument #" + std::to_string(i) +
                                    " at offset " + std::to_string(check.error_offset) +
                                    " (" + check.error_code + ")";
                return out;
            }
            out.args.push_back(std::move(converted));
        }
    } catch (...) {
        out.ok = false;
        out.args.clear();
        out.error_message = "Failed to collect UTF-16 command-line arguments";
    }
    return out;
}

BAASCliArgCollectResult baas_collect_utf8_args(int argc, char** argv) noexcept
{
    try {
#ifdef _WIN32
        int wargc = 0;
        std::unique_ptr<LPWSTR, LocalFreeDeleter> wargv(CommandLineToArgvW(GetCommandLineW(), &wargc));
        if (wargv != nullptr && wargc > 0) {
            std::vector<std::u16string> wide_args;
            wide_args.reserve(static_cast<std::size_t>(wargc));
            for (int i = 0; i < wargc; ++i) {
                const std::wstring_view ws(wargv.get()[i] == nullptr ? L"" : wargv.get()[i]);
                wide_args.emplace_back(reinterpret_cast<const char16_t*>(ws.data()), ws.size());
            }
            return baas_collect_utf8_args_from_utf16(wide_args);
        }
#endif
        std::vector<std::string> raw_args;
        if (argc > 0 && argv != nullptr) {
            raw_args.reserve(static_cast<std::size_t>(argc));
            for (int i = 0; i < argc; ++i) {
                raw_args.emplace_back(argv[i] == nullptr ? "" : argv[i]);
            }
        }
        return baas_collect_utf8_args_from_utf8(raw_args);
    } catch (...) {
        return BAASCliArgCollectResult{false, {}, 0, "Failed to collect command-line arguments"};
    }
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
