#ifndef BAAS_CPP_UTILS_BAASSTRINGUTIL_H_
#define BAAS_CPP_UTILS_BAASSTRINGUTIL_H_

#include <cstddef>
#include <cstdint>
#include <regex>
#include <string>
#include <type_traits>
#include <vector>

#include "core_defines.h"

BAAS_NAMESPACE_BEGIN

class BAASStringUtil {
public:
    // Format the low 16 bits of an integer as a 4-char lowercase hex string (e.g. 27 -> "001b").
    static std::string int2hex(int a);

    // Parse up to `length` leading hex characters into an integer (stops at first non-hex byte).
    static int hex2int(
            const std::string& input,
            int length
    );

    // Decode up to `length` big-endian bytes into a 32-bit integer value.
    static int unsignedBinary2int(
            const std::string& input,
            int length
    );

    // Encode a 32-bit integer as 4 little-endian bytes.
    static std::string changeEndian(int a);

    static void stringReplace(
            const std::string& old_str,
            const std::string& new_str,
            std::string& target
    );

    // Split `src` by string `separator`, preserving empty segments (e.g. "a,,b," -> 4 items).
    static void stringSplit(
            const std::string& src,
            const std::string& separator,
            std::vector<std::string>& dst
    );

    // Split `src` by char `separator`, skipping empty segments (e.g. "/a/b/" -> 2 items).
    static void stringSplit(
            const std::string& src,
            char separator,
            std::vector<std::string>& dst
    );

    static void stringJoin(
            const std::vector<std::string>& src,
            const std::string& joiner,
            std::string& dst
    );

    static void re_find_all(
            const std::string& src,
            const std::string& pattern,
            std::vector<std::smatch>& dst
    );

    static void re_find_all(
            const std::string& src,
            const std::string& pattern,
            std::vector<std::string>& dst
    );

    static void re_find(
            const std::string& src,
            const std::string& pattern,
            std::string& dst
    );

    static bool re_match(
            const std::string& src,
            const std::string& pattern
    );

    template <typename T>
    static inline void append_big_endian(
            std::string& dst,
            T src
    )
    {
        using UnsignedT = std::make_unsigned_t<T>;
        const auto bits = static_cast<UnsignedT>(src);
        char buf[sizeof(T)];
        for (std::size_t i = 0; i < sizeof(T); ++i) {
            buf[i] = static_cast<char>((bits >> ((sizeof(T) - 1 - i) * 8u)) & 0xFFu);
        }
        dst.append(buf, sizeof(T));
    }

    static bool str2wstr(
            const std::string& in,
            std::wstring& out
    );

    static bool wstr2str(
            const std::wstring& in,
            std::string& out
    );

    [[nodiscard]] static std::string format_battle_time_ms(int milliseconds);
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_UTILS_BAASSTRINGUTIL_H_
