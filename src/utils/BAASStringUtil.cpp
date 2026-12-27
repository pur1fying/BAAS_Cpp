#include "utils/BAASStringUtil.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>

#include <simdutf.h>

#include "utils/BAASTextUtil.h"

BAAS_NAMESPACE_BEGIN

namespace {

std::string extract_preferred_match(const std::smatch& match)
{
    for (std::size_t i = 1; i < match.size(); ++i) {
        if (match[i].matched) {
            return match[i].str();
        }
    }
    return match[0].str();
}

} // namespace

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
        } else {
            break;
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

std::string BAASStringUtil::changeEndian(int a)
{
    const auto bits = static_cast<std::uint32_t>(a);
    char buf[4];
    for (std::size_t i = 0; i < 4; ++i) {
        buf[i] = static_cast<char>((bits >> (i * 8u)) & 0xFFu);
    }
    return std::string(buf, 4);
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
    std::size_t pos = target.find(old_str);
    if (pos == std::string::npos) {
        return;
    }

    const bool aliased = (&old_str == &target) || (&new_str == &target);
    if (!aliased && old_str.size() == new_str.size()) {
        const std::size_t len = old_str.size();
        while (pos != std::string::npos) {
            std::memcpy(target.data() + pos, new_str.data(), len);
            pos = target.find(old_str, pos + len);
        }
        return;
    }

    std::string out;
    out.reserve(target.size());
    std::size_t last = 0;
    while (pos != std::string::npos) {
        out.append(target.data() + last, pos - last);
        out.append(new_str);
        last = pos + old_str.size();
        pos = target.find(old_str, last);
    }
    out.append(target.data() + last, target.size() - last);
    target.swap(out);
}

void BAASStringUtil::stringSplit(
        const std::string& src,
        const std::string& separator,
        std::vector<std::string>& dst
)
{
    std::vector<std::string> out;
    if (src.empty()) {
        dst.swap(out);
        return;
    }
    if (separator.empty()) {
        out.push_back(src);
        dst.swap(out);
        return;
    }
    std::size_t current_start = 0;
    std::size_t current_end = src.find(separator, current_start);
    while (current_end != std::string::npos) {
        out.emplace_back(src, current_start, current_end - current_start);
        current_start = current_end + separator.length();
        current_end = src.find(separator, current_start);
    }
    out.emplace_back(src, current_start, src.size() - current_start);
    dst.swap(out);
}

void BAASStringUtil::stringSplit(
        const std::string& src,
        char separator,
        std::vector<std::string>& dst
)
{
    std::vector<std::string> out;
    std::size_t current_start = 0;
    std::size_t current_end = src.find(separator, current_start);
    while (current_end != std::string::npos) {
        if (current_start != current_end) {
            out.emplace_back(src, current_start, current_end - current_start);
        }
        current_start = current_end + 1;
        current_end = src.find(separator, current_start);
    }
    if (current_start < src.size()) {
        out.emplace_back(src, current_start, src.size() - current_start);
    }
    dst.swap(out);
}

void BAASStringUtil::stringJoin(
        const std::vector<std::string>& src,
        const std::string& joiner,
        std::string& dst
)
{
    if (src.empty()) {
        dst.clear();
        return;
    }
    std::size_t total = (src.size() - 1) * joiner.size();
    for (const std::string& item : src) {
        total += item.size();
    }
    std::string out;
    out.reserve(total);
    for (std::size_t i = 0; i < src.size(); ++i) {
        out.append(src[i]);
        if (i + 1 < src.size()) {
            out.append(joiner);
        }
    }
    dst.swap(out);
}

void BAASStringUtil::re_find_all(
        const std::string& src,
        const std::string& pattern,
        std::vector<std::smatch>& dst
)
{
    std::vector<std::smatch> out;
    const std::regex regex_pattern(pattern);
    for (std::sregex_iterator it(src.cbegin(), src.cend(), regex_pattern), end; it != end; ++it) {
        out.push_back(*it);
    }
    dst.swap(out);
}

void BAASStringUtil::re_find_all(
        const std::string& src,
        const std::string& pattern,
        std::vector<std::string>& dst
)
{
    std::vector<std::string> out;
    const std::regex regex_pattern(pattern);
    for (std::sregex_iterator it(src.cbegin(), src.cend(), regex_pattern), end; it != end; ++it) {
        out.push_back(extract_preferred_match(*it));
    }
    dst.swap(out);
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
        dst = extract_preferred_match(match);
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

    static_assert(
            sizeof(wchar_t) == sizeof(char16_t) || sizeof(wchar_t) == sizeof(char32_t),
            "Unsupported wchar_t width"
    );

    if constexpr (sizeof(wchar_t) == 2) {
        if (in.size() > out.max_size()) {
            return false;
        }
        constexpr std::size_t kStackUnits = 512;
        if (in.size() <= kStackUnits) {
            wchar_t stack_buf[kStackUnits];
            const simdutf::result res = simdutf::convert_utf8_to_utf16_with_errors(
                    in.data(),
                    in.size(),
                    reinterpret_cast<char16_t*>(stack_buf)
            );
            if (res.error != simdutf::SUCCESS) {
                return false;
            }
            out.assign(stack_buf, res.count);
            return true;
        }
        out.resize(in.size());
        const simdutf::result res = simdutf::convert_utf8_to_utf16_with_errors(
                in.data(),
                in.size(),
                reinterpret_cast<char16_t*>(out.data())
        );
        if (res.error != simdutf::SUCCESS) {
            out.clear();
            return false;
        }
        out.resize(res.count);
        return true;
    } else {
        if (in.size() > out.max_size()) {
            return false;
        }
        out.resize(in.size());
        const simdutf::result res = simdutf::convert_utf8_to_utf32_with_errors(
                in.data(),
                in.size(),
                reinterpret_cast<char32_t*>(out.data())
        );
        if (res.error != simdutf::SUCCESS) {
            out.clear();
            return false;
        }
        out.resize(res.count);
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

    static_assert(
            sizeof(wchar_t) == sizeof(char16_t) || sizeof(wchar_t) == sizeof(char32_t),
            "Unsupported wchar_t width"
    );

    if constexpr (sizeof(wchar_t) == 2) {
        const std::u16string_view view(
                reinterpret_cast<const char16_t*>(in.data()),
                in.size()
        );
        return BAASTextUtil::utf16le_to_utf8(view, out).ok;
    } else {
        if (in.size() > out.max_size() / 4) {
            return false;
        }
        out.resize(in.size() * 4);
        const simdutf::result res = simdutf::convert_utf32_to_utf8_with_errors(
                reinterpret_cast<const char32_t*>(in.data()),
                in.size(),
                out.data()
        );
        if (res.error != simdutf::SUCCESS) {
            out.clear();
            return false;
        }
        out.resize(res.count);
        return true;
    }
}

std::string BAASStringUtil::format_battle_time_ms(int milliseconds)
{
    if (milliseconds < 0) {
        milliseconds = 0;
    }
    const int minutes = milliseconds / (60 * 1000);
    const int rem = milliseconds % (60 * 1000);
    const int seconds = rem / 1000;
    const int ms = rem % 1000;

    char buf[16];
    char* p = buf;
    if (minutes < 100) {
        *p++ = static_cast<char>('0' + (minutes / 10));
        *p++ = static_cast<char>('0' + (minutes % 10));
    } else {
        char rev[10];
        int n = 0;
        int m = minutes;
        while (m > 0) {
            rev[n++] = static_cast<char>('0' + (m % 10));
            m /= 10;
        }
        while (n > 0) {
            *p++ = rev[--n];
        }
    }
    *p++ = ':';
    *p++ = static_cast<char>('0' + (seconds / 10));
    *p++ = static_cast<char>('0' + (seconds % 10));
    *p++ = '.';
    *p++ = static_cast<char>('0' + (ms / 100));
    *p++ = static_cast<char>('0' + ((ms / 10) % 10));
    *p++ = static_cast<char>('0' + (ms % 10));
    return std::string(buf, static_cast<std::size_t>(p - buf));
}

BAAS_NAMESPACE_END
