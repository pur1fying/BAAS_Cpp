#include "cli/BAASCliCore.h"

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
    if (input.empty()) {
        return BAASCliUtfResult{true, 0, "SUCCESS"};
    }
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

} // namespace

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
    if (transcode_utf16_scalar(u16, out, false).ok) {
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
                wide_args.emplace_back(ws.begin(), ws.end());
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

BAAS_NAMESPACE_END
