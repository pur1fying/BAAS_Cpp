#ifndef BAAS_CPP_UTILS_BAASTEXTUTIL_H_
#define BAAS_CPP_UTILS_BAASTEXTUTIL_H_

#include <cstddef>
#include <filesystem>
#include <string>
#include <string_view>

#include "core_defines.h"

BAAS_NAMESPACE_BEGIN

struct BAASUtfValidationResult {
    bool ok = true;
    std::size_t error_offset = 0;
    std::string_view error_code;
};

class BAASTextUtil {
public:
    [[nodiscard]] static bool is_valid_utf8(std::string_view input) noexcept;

    [[nodiscard]] static BAASUtfValidationResult validate_utf8(std::string_view input) noexcept;

    [[nodiscard]] static BAASUtfValidationResult validate_utf16le(std::u16string_view input) noexcept;

    [[nodiscard]] static BAASUtfValidationResult utf16le_to_utf8(
            std::u16string_view input,
            std::string& out
    );

    [[nodiscard]] static BAASUtfValidationResult utf8_to_utf16le(
            std::string_view input,
            std::u16string& out
    );

    [[nodiscard]] static std::string sanitize_utf8(std::string_view input);

    [[nodiscard]] static bool try_utf8_to_path(
            std::string_view utf8,
            std::filesystem::path& out
    );

    [[nodiscard]] static std::filesystem::path utf8_to_path(std::string_view utf8);

    [[nodiscard]] static std::string path_to_utf8(const std::filesystem::path& path);

    [[nodiscard]] static std::string sha256_hex(std::string_view data);
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_UTILS_BAASTEXTUTIL_H_
