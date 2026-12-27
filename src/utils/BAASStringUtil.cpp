#include "utils/BAASStringUtil.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>

#include "utils/BAASTextUtil.h"

BAAS_NAMESPACE_BEGIN

std::string BAASStringUtil::int2hex(int a)
{
    const auto bits = static_cast<std::uint32_t>(a);
    constexpr char kHexDigits[] = "0123456789abcdef";
    std::string out(4, '0');
    for (std::size_t i = 0; i < 4; ++i) {
        out[i] = kHexDigits[(bits >> ((3u - i) * 4u)) & 0xFu];
    }
    return out;
}

int BAASStringUtil::hex2int(
        const std::string& input,
        int length
)
{
    if (length <= 0) {
        return 0;
    }
    const std::size_t count = std::min<std::size_t>(static_cast<std::size_t>(length), input.size());
    std::uint32_t output = 0;
    for (std::size_t i = 0; i < count; ++i) {
        const char ch = input[i];
        if (ch >= '0' && ch <= '9') {
            output = (output * 16u) + static_cast<std::uint32_t>(ch - '0');
        } else if (ch >= 'A' && ch <= 'F') {
            output = (output * 16u) + static_cast<std::uint32_t>(ch - 'A' + 10);
        } else if (ch >= 'a' && ch <= 'f') {
            output = (output * 16u) + static_cast<std::uint32_t>(ch - 'a' + 10);
        }
    }
    return static_cast<int>(output);
}

int BAASStringUtil::unsignedBinary2int(
        const std::string& input,
        int length
)
{
    if (length <= 0) {
        return 0;
    }
    const std::size_t count = std::min<std::size_t>(static_cast<std::size_t>(length), input.size());
    std::uint32_t output = 0;
    for (std::size_t i = 0; i < count; ++i) {
        output = (output << 8u) | static_cast<std::uint8_t>(input[i]);
    }
    return static_cast<int>(output);
}

int BAASStringUtil::binary2int(
        const std::string& input,
        int length
)
{
    if (length <= 0) {
        return 0;
    }
    const std::size_t count = std::min<std::size_t>(
            static_cast<std::size_t>(length),
            std::min<std::size_t>(input.size(), 4u)
    );
    std::uint32_t res = 0;
    for (std::size_t i = 0; i < count; ++i) {
        const std::uint32_t byte = static_cast<std::uint8_t>(input[i]);
        res |= (byte << ((3u - i) * 8u));
    }
    return static_cast<int>(res);
}

std::string BAASStringUtil::changeEndian(int a)
{
    const auto bits = static_cast<std::uint32_t>(a);
    std::string out;
    out.reserve(4);
    for (std::size_t i = 0; i < 4; ++i) {
        out.push_back(static_cast<char>((bits >> (i * 8u)) & 0xFFu));
    }
    return out;
}

void BAASStringUtil::stringReplace(
        const std::string& old_str,
        const std::string& new_str,
        std::string& target
)
{
    if (old_str.empty()) {
        return;
    }
    std::size_t start = 0;
    while ((start = target.find(old_str, start)) != std::string::npos) {
        target.replace(start, old_str.length(), new_str);
        start += new_str.length();
    }
}

void BAASStringUtil::stringSplit(
        const std::string& src,
        const std::string& separator,
        std::vector<std::string>& dst
)
{
    dst.clear();
    if (src.empty()) {
        return;
    }
    if (separator.empty()) {
        dst.push_back(src);
        return;
    }
    std::size_t current_start = 0;
    std::size_t current_end = src.find(separator, current_start);
    while (current_end != std::string::npos) {
        dst.push_back(src.substr(current_start, current_end - current_start));
        current_start = current_end + separator.length();
        current_end = src.find(separator, current_start);
    }
    dst.push_back(src.substr(current_start));
}

void BAASStringUtil::stringSplit(
        const std::string& src,
        char separator,
        std::vector<std::string>& dst
)
{
    dst.clear();
    std::size_t current_start = 0;
    std::size_t current_end = src.find(separator, current_start);
    while (current_end != std::string::npos) {
        if (current_start != current_end) {
            dst.push_back(src.substr(current_start, current_end - current_start));
        }
        current_start = current_end + 1;
        current_end = src.find(separator, current_start);
    }
    if (current_start < src.size()) {
        dst.push_back(src.substr(current_start));
    }
}

void BAASStringUtil::stringJoin(
        const std::vector<std::string>& src,
        const std::string& joiner,
        std::string& dst
)
{
    dst.clear();
    for (std::size_t i = 0; i < src.size(); ++i) {
        dst += src[i];
        if (i + 1 < src.size()) {
            dst += joiner;
        }
    }
}

void BAASStringUtil::re_find_all(
        const std::string& src,
        const std::string& pattern,
        std::vector<std::smatch>& dst
)
{
    dst.clear();
    const std::regex regex_pattern(pattern);
    auto search_start = src.cbegin();
    std::smatch match;
    while (std::regex_search(search_start, src.cend(), match, regex_pattern)) {
        dst.push_back(match);
        if (match.length() == 0) {
            if (match.suffix().first == src.cend()) {
                break;
            }
            search_start = match.suffix().first + 1;
        } else {
            search_start = match.suffix().first;
        }
    }
}

void BAASStringUtil::re_find_all(
        const std::string& src,
        const std::string& pattern,
        std::vector<std::string>& dst
)
{
    dst.clear();
    const std::regex regex_pattern(pattern);
    auto search_start = src.cbegin();
    std::smatch match;
    while (std::regex_search(search_start, src.cend(), match, regex_pattern)) {
        dst.push_back(match.size() > 1 ? match[1].str() : match[0].str());
        if (match.length() == 0) {
            if (match.suffix().first == src.cend()) {
                break;
            }
            search_start = match.suffix().first + 1;
        } else {
            search_start = match.suffix().first;
        }
    }
}

void BAASStringUtil::re_find(
        const std::string& src,
        const std::string& pattern,
        std::string& dst
)
{
    const std::regex regex_pattern(pattern);
    std::smatch match;
    if (std::regex_search(src, match, regex_pattern)) {
        dst = match.size() > 1 ? match[1].str() : match[0].str();
    } else {
        dst.clear();
    }
}

bool BAASStringUtil::re_match(
        const std::string& src,
        const std::string& pattern
)
{
    const std::regex regex_pattern(pattern);
    return std::regex_match(src, regex_pattern);
}

bool BAASStringUtil::str2wstr(
        const std::string& in,
        std::wstring& out
)
{
    out.clear();
    if (in.empty()) {
        return true;
    }

    std::u16string u16;
    if (!BAASTextUtil::utf8_to_utf16le(in, u16).ok) {
        return false;
    }

    if constexpr (sizeof(wchar_t) == 2) {
        out.assign(u16.begin(), u16.end());
        return true;
    } else {
        out.reserve(u16.size());
        std::size_t i = 0;
        while (i < u16.size()) {
            const std::uint32_t unit = static_cast<std::uint32_t>(u16[i]);
            if (unit >= 0xD800u && unit <= 0xDBFFu && i + 1 < u16.size()) {
                const std::uint32_t low = static_cast<std::uint32_t>(u16[i + 1]);
                const std::uint32_t cp =
                        0x10000u + (((unit - 0xD800u) << 10u) | (low - 0xDC00u));
                out.push_back(static_cast<wchar_t>(cp));
                i += 2;
            } else {
                out.push_back(static_cast<wchar_t>(unit));
                ++i;
            }
        }
        return true;
    }
}

bool BAASStringUtil::wstr2str(
        const std::wstring& in,
        std::string& out
)
{
    out.clear();
    if (in.empty()) {
        return true;
    }

    std::u16string u16;
    if constexpr (sizeof(wchar_t) == 2) {
        u16.assign(in.begin(), in.end());
    } else {
        u16.reserve(in.size());
        for (const wchar_t wc : in) {
            const std::uint32_t cp = static_cast<std::uint32_t>(wc);
            if (cp > 0x10FFFFu || (cp >= 0xD800u && cp <= 0xDFFFu)) {
                return false;
            }
            if (cp <= 0xFFFFu) {
                u16.push_back(static_cast<char16_t>(cp));
            } else {
                const std::uint32_t v = cp - 0x10000u;
                u16.push_back(static_cast<char16_t>(0xD800u | (v >> 10u)));
                u16.push_back(static_cast<char16_t>(0xDC00u | (v & 0x3FFu)));
            }
        }
    }

    return BAASTextUtil::utf16le_to_utf8(u16, out).ok;
}

BAAS_NAMESPACE_END
