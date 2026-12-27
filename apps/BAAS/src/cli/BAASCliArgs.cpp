#include "cli/BAASCliArgs.h"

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

#include <cstdint>
#include <limits>
#include <memory>
#include <system_error>

BAAS_NAMESPACE_BEGIN

namespace {

constexpr std::string_view kReplacementCharUtf8 = "\xEF\xBF\xBD";

constexpr bool is_utf8_cont(std::uint8_t b) noexcept
{
    return (b & 0xC0u) == 0x80u;
}

// Unified RFC 3629 step validator + Unicode Table 3-7 maximal valid subpart length.
// Returns valid sequence length (1..4) or 0 on error (setting subpart_len and err).
std::size_t utf8_step(
        std::string_view input,
        std::size_t i,
        std::size_t& subpart_len,
        BAASCliUtfResult& err
) noexcept
{
    subpart_len = 1;
    const std::size_t n = input.size();
    const auto b0 = static_cast<std::uint8_t>(input[i]);
    if (b0 == 0x00u) {
        err = {false, i, "EMBEDDED_NUL"};
        return 0;
    }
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
    if (len == 3 && b0 == 0xE0u && b1 >= 0x80u && b1 < 0xA0u) {
        err = {false, i, "OVERLONG"};
        return 0;
    }
    if (len == 3 && b0 == 0xEDu && b1 >= 0xA0u && b1 <= 0xBFu) {
        err = {false, i, "SURROGATE"};
        return 0;
    }
    if (len == 4 && b0 == 0xF0u && b1 >= 0x80u && b1 < 0x90u) {
        err = {false, i, "OVERLONG"};
        return 0;
    }
    if (len == 4 && b0 == 0xF4u && b1 >= 0x90u && b1 <= 0xBFu) {
        err = {false, i, "TOO_LARGE"};
        return 0;
    }
    if (!is_utf8_cont(b1)) {
        err = {false, i + 1, "HEADER_BITS"};
        return 0;
    }
    for (std::size_t k = 2; k < len; ++k) {
        if (i + k >= n) {
            subpart_len = k;
            err = {false, i, "TOO_SHORT"};
            return 0;
        }
        if (!is_utf8_cont(static_cast<std::uint8_t>(input[i + k]))) {
            subpart_len = k;
            err = {false, i + k, "HEADER_BITS"};
            return 0;
        }
    }
    subpart_len = len;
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

template <typename CharT>
BAASCliUtfResult transcode_utf16_scalar(
        std::basic_string_view<CharT> input,
        std::string& out,
        bool replace_invalid
)
{
    out.clear();
    if (input.empty()) {
        return BAASCliUtfResult{};
    }
    out.reserve(input.size());
    for (std::size_t i = 0; i < input.size(); ++i) {
        const auto unit = static_cast<std::uint32_t>(static_cast<std::uint16_t>(input[i]));
        if (unit == 0x0000u && !replace_invalid) {
            out.clear();
            return {false, i, "EMBEDDED_NUL"};
        }
        if (unit >= 0xD800u && unit <= 0xDBFFu) {
            if (i + 1 < input.size()) {
                const auto low = static_cast<std::uint32_t>(static_cast<std::uint16_t>(input[i + 1]));
                if (low >= 0xDC00u && low <= 0xDFFFu) {
                    append_codepoint_utf8(0x10000u + (((unit - 0xD800u) << 10u) | (low - 0xDC00u)), out);
                    ++i;
                    continue;
                }
            }
            if (!replace_invalid) {
                out.clear();
                return {false, i, "SURROGATE"};
            }
            out.append(kReplacementCharUtf8);
            continue;
        }
        if (unit >= 0xDC00u && unit <= 0xDFFFu) {
            if (!replace_invalid) {
                out.clear();
                return {false, i, "SURROGATE"};
            }
            out.append(kReplacementCharUtf8);
            continue;
        }
        append_codepoint_utf8(unit, out);
    }
    return BAASCliUtfResult{};
}

template <typename CharT>
bool equals_ascii(std::basic_string_view<CharT> value, std::string_view ascii) noexcept
{
    if (value.size() != ascii.size()) {
        return false;
    }
    for (std::size_t i = 0; i < ascii.size(); ++i) {
        if (static_cast<std::uint32_t>(value[i]) != static_cast<std::uint8_t>(ascii[i])) {
            return false;
        }
    }
    return true;
}

template <typename CharT>
bool starts_with_ascii(std::basic_string_view<CharT> value, std::string_view prefix) noexcept
{
    return value.size() >= prefix.size() && equals_ascii(value.substr(0, prefix.size()), prefix);
}

template <typename Getter>
std::string detect_failed_command_hint(std::size_t count, Getter get_arg)
{
    if (count <= 1) {
        return {};
    }
    const auto first = get_arg(1);
    if (equals_ascii(first, "mcp")) {
        return "mcp";
    }
    if (equals_ascii(first, "check")) {
        return "check";
    }
    if (!starts_with_ascii(first, "--") || equals_ascii(first, "--")) {
        return {};
    }
    bool saw_check = false;
    for (std::size_t i = 1; i < count; ++i) {
        const auto token = get_arg(i);
        if (equals_ascii(token, "--")) {
            break;
        }
        if (equals_ascii(token, "--mcp") || starts_with_ascii(token, "--mcp=")) {
            return "mcp";
        }
        if (equals_ascii(token, "--check") || starts_with_ascii(token, "--check=")) {
            saw_check = true;
        }
    }
    return saw_check ? std::string("check") : std::string{};
}

template <typename Getter, typename ConvertFn>
BAASCliArgCollectResult collect_args_impl(
        std::size_t count,
        Getter get_arg,
        ConvertFn convert_fn,
        std::string_view encoding_label
) noexcept
{
    BAASCliArgCollectResult out;
    try {
        out.args.reserve(count);
        for (std::size_t i = 0; i < count; ++i) {
            std::string converted;
            const BAASCliUtfResult check = convert_fn(get_arg(i), converted);
            if (!check.ok) {
                out.ok = false;
                out.args.clear();
                out.failed_arg_index = i;
                out.failed_command_hint = detect_failed_command_hint(count, get_arg);
                out.error_message = "Invalid " + std::string(encoding_label) + " in argument #" +
                                    std::to_string(i) + " at offset " + std::to_string(check.error_offset) +
                                    " (" + std::string(check.error_code) + ")";
                return out;
            }
            out.args.push_back(std::move(converted));
        }
    } catch (...) {
        out.ok = false;
        out.args.clear();
        out.error_message = "Failed to collect command-line arguments";
    }
    return out;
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
    wchar_t stack_buf[512];
    const DWORD fast_size = GetModuleFileNameW(nullptr, stack_buf, 512);
    if (fast_size > 0 && fast_size < 512) {
        return std::filesystem::path(std::wstring_view(stack_buf, fast_size));
    }
    std::vector<wchar_t> heap_buf(32768);
    const DWORD size = GetModuleFileNameW(nullptr, heap_buf.data(), static_cast<DWORD>(heap_buf.size()));
    if (size > 0 && size < heap_buf.size()) {
        return std::filesystem::path(std::wstring_view(heap_buf.data(), size));
    }
#elif defined(__APPLE__)
    std::uint32_t size = 0;
    _NSGetExecutablePath(nullptr, &size);
    std::vector<char> buffer(size);
    if (_NSGetExecutablePath(buffer.data(), &size) == 0) {
        std::error_code ec;
        if (const auto canonical = std::filesystem::canonical(buffer.data(), ec); !ec) {
            return canonical;
        }
    }
#else
    std::error_code ec;
    if (const auto path = std::filesystem::read_symlink("/proc/self/exe", ec); !ec) {
        return path;
    }
#endif
    return {};
}

} // namespace

BAASCliUtfResult baas_cli_validate_utf8(std::string_view input) noexcept
{
    BAASCliUtfResult err;
    std::size_t subpart = 1;
    for (std::size_t i = 0; i < input.size();) {
        const std::size_t len = utf8_step(input, i, subpart, err);
        if (len == 0) {
            return err;
        }
        i += len;
    }
    return BAASCliUtfResult{};
}

std::string baas_cli_sanitize_utf8(std::string_view input)
{
    if (input.empty()) {
        return {};
    }
    std::string out;
    out.reserve(input.size() + 8);
    BAASCliUtfResult ignored;
    std::size_t subpart = 1;
    for (std::size_t i = 0; i < input.size();) {
        const std::size_t len = utf8_step(input, i, subpart, ignored);
        if (len > 0) {
            out.append(input.data() + i, len);
            i += len;
        } else {
            out.append(kReplacementCharUtf8);
            i += subpart;
        }
    }
    return out;
}

BAASCliUtfResult baas_cli_utf16_to_utf8(std::u16string_view input, std::string& out)
{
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
    std::string out;
    (void)transcode_utf16_scalar(std::wstring_view(native), out, true);
    return out;
#else
    return baas_cli_sanitize_utf8(native);
#endif
}

std::filesystem::path baas_cli_resolve_project_dir(const std::filesystem::path& explicit_dir)
{
    std::error_code ec;
    if (!explicit_dir.empty()) {
        const auto abs_dir = std::filesystem::absolute(explicit_dir, ec);
        return (ec ? explicit_dir : abs_dir).lexically_normal();
    }
    const std::filesystem::path exe_dir = current_executable_path().parent_path();
    if (!exe_dir.empty() && std::filesystem::is_regular_file(exe_dir / "resource" / "static.json", ec)) {
        return exe_dir;
    }
    ec.clear();
    const auto cwd = std::filesystem::current_path(ec);
    return ec ? std::filesystem::path{} : cwd;
}

BAASCliArgCollectResult baas_collect_utf8_args_from_utf8(const std::vector<std::string>& raw_args) noexcept
{
    return collect_args_impl(
            raw_args.size(),
            [&](std::size_t idx) noexcept { return std::string_view(raw_args[idx]); },
            [](std::string_view sv, std::string& dst) {
                const BAASCliUtfResult r = baas_cli_validate_utf8(sv);
                if (r.ok) {
                    dst.assign(sv);
                }
                return r;
            },
            "UTF-8"
    );
}

BAASCliArgCollectResult baas_collect_utf8_args_from_utf16(const std::vector<std::u16string>& wide_args) noexcept
{
    return collect_args_impl(
            wide_args.size(),
            [&](std::size_t idx) noexcept { return std::u16string_view(wide_args[idx]); },
            [](std::u16string_view sv, std::string& dst) { return transcode_utf16_scalar(sv, dst, false); },
            "UTF-16"
    );
}

BAASCliArgCollectResult baas_collect_utf8_args(int argc, char** argv) noexcept
{
    try {
#ifdef _WIN32
        int wargc = 0;
        std::unique_ptr<LPWSTR, LocalFreeDeleter> wargv(CommandLineToArgvW(GetCommandLineW(), &wargc));
        if (wargv != nullptr && wargc > 0) {
            return collect_args_impl(
                    static_cast<std::size_t>(wargc),
                    [&](std::size_t idx) noexcept {
                        const wchar_t* p = wargv.get()[idx];
                        return std::wstring_view(p == nullptr ? L"" : p);
                    },
                    [](std::wstring_view sv, std::string& dst) { return transcode_utf16_scalar(sv, dst, false); },
                    "UTF-16"
            );
        }
#endif
        const std::size_t count = (argc > 0 && argv != nullptr) ? static_cast<std::size_t>(argc) : 0;
        return collect_args_impl(
                count,
                [&](std::size_t idx) noexcept {
                    return std::string_view(argv[idx] == nullptr ? "" : argv[idx]);
                },
                [](std::string_view sv, std::string& dst) {
                    const BAASCliUtfResult r = baas_cli_validate_utf8(sv);
                    if (r.ok) {
                        dst.assign(sv);
                    }
                    return r;
                },
                "UTF-8"
        );
    } catch (...) {
        return BAASCliArgCollectResult{false, {}, 0, {}, "Failed to collect command-line arguments"};
    }
}

BAAS_NAMESPACE_END
