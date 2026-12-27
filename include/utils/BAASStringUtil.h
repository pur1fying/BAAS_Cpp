#ifndef BAAS_CPP_UTILS_BAASSTRINGUTIL_H_
#define BAAS_CPP_UTILS_BAASSTRINGUTIL_H_

#include <cstddef>
#include <cstdint>
#include <format>
#include <regex>
#include <string>
#include <type_traits>
#include <vector>

#include "core_defines.h"

BAAS_NAMESPACE_BEGIN

class BAASStringUtil {
public:
    // Convert integer to 4-char lowercase hex string (e.g. 5 -> "0005").
    static std::string int2hex(int a);

    // Convert hex string to integer (e.g. "001B" -> 27).
    static int hex2int(
            const std::string& input,
            int length
    );

    static int unsignedBinary2int(
            const std::string& input,
            int length
    );

    static int binary2int(
            const std::string& input,
            int length
    );

    static std::string changeEndian(int a);

    static void stringReplace(
            const std::string& old_str,
            const std::string& new_str,
            std::string& target
    );

    static void stringSplit(
            const std::string& src,
            const std::string& separator,
            std::vector<std::string>& dst
    );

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
        for (std::size_t i = sizeof(T); i > 0; --i) {
            dst.push_back(static_cast<char>((bits >> ((i - 1) * 8u)) & 0xFFu));
        }
    }

    static bool str2wstr(
            const std::string& in,
            std::wstring& out
    );

    static bool wstr2str(
            const std::wstring& in,
            std::string& out
    );

    static inline std::string format_battle_time_ms(int milliseconds)
    {
        if (milliseconds < 0) {
            milliseconds = 0;
        }
        const int minutes = milliseconds / (60 * 1000);
        const int seconds = (milliseconds % (60 * 1000)) / 1000;
        const int ms = milliseconds % 1000;
        return std::format("{:02}:{:02}.{:03}", minutes, seconds, ms);
    }
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_UTILS_BAASSTRINGUTIL_H_
