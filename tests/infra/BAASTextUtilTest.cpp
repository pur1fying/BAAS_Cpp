#include "RuntimePaths.h"
#include "utils/BAASStringUtil.h"
#include "utils/BAASTextUtil.h"

#if defined(SIMDUTF_H)
#error "BAAS::TextUtil public headers must not leak <simdutf.h>!"
#endif
#if defined(SPDLOG_VERSION) || defined(SPDLOG_H)
#error "BAAS::TextUtil public headers must not leak <spdlog/*>!"
#endif
#if defined(OPENCV_ALL_HPP) || defined(OPENCV_CORE_HPP) || defined(CV_VERSION)
#error "BAAS::TextUtil public headers must not leak OpenCV!"
#endif

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <random>
#include <stdexcept>
#include <string>
#include <vector>

#include "BAASExceptions.h"

namespace {

void require(
        bool condition,
        const std::string& message,
        const char* file,
        int line
)
{
    if (!condition) {
        throw std::runtime_error(
                std::string(file) + ":" + std::to_string(line) + " assertion failed: " + message
        );
    }
}

#define REQUIRE(cond, msg) require((cond), (msg), __FILE__, __LINE__)

class ScopedTempDir {
public:
    explicit ScopedTempDir(const std::string& prefix)
    {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        std::random_device rd;
        path_ = std::filesystem::temp_directory_path() /
                (prefix + "_" + std::to_string(stamp) + "_" + std::to_string(rd()));
        std::filesystem::create_directories(path_);
    }

    ~ScopedTempDir()
    {
        std::error_code ec;
        std::filesystem::remove_all(path_, ec);
    }

    ScopedTempDir(const ScopedTempDir&) = delete;
    ScopedTempDir& operator=(const ScopedTempDir&) = delete;

    [[nodiscard]] const std::filesystem::path& path() const noexcept
    {
        return path_;
    }

private:
    std::filesystem::path path_;
};

void test_utf_roundtrip_ascii_cjk_emoji()
{
    const std::vector<std::string> samples = {
            "",
            "Hello, BAAS_Cpp 2026!",
            "测试🚀",
            "中文日本語한국어_BlueArchive_🎮🚀✨",
            std::string(200, 'A') + "测试🚀" + std::string(150, 'z')
    };

    for (const std::string& sample : samples) {
        const auto val8 = baas::BAASTextUtil::validate_utf8(sample);
        REQUIRE(val8.ok && val8.error_code == "SUCCESS", "Valid UTF-8 must pass validate_utf8");

        std::u16string u16;
        const auto to16 = baas::BAASTextUtil::utf8_to_utf16le(sample, u16);
        REQUIRE(to16.ok, "utf8_to_utf16le must succeed on valid UTF-8");

        const auto val16 = baas::BAASTextUtil::validate_utf16le(u16);
        REQUIRE(val16.ok && val16.error_code == "SUCCESS", "Converted UTF-16LE must validate");

        std::string back8;
        const auto to8 = baas::BAASTextUtil::utf16le_to_utf8(u16, back8);
        REQUIRE(to8.ok && back8 == sample, "UTF-8 -> UTF-16LE -> UTF-8 roundtrip must be lossless");
    }
}

void test_utf_error_offsets_and_clean_output()
{
    // 1. Truncated multi-byte UTF-8 after ASCII prefix.
    {
        const std::string truncated = "hello\xE6\xB5"; // Missing 3rd byte of U+6D4B.
        const auto res = baas::BAASTextUtil::validate_utf8(truncated);
        REQUIRE(!res.ok, "Truncated UTF-8 must fail validation");
        REQUIRE(res.error_offset == 5, "Truncated UTF-8 offset must point to broken sequence start");
        REQUIRE(res.error_code == "TOO_SHORT", "Truncated UTF-8 error code must be TOO_SHORT");

        std::u16string out = u"sentinel";
        const auto conv = baas::BAASTextUtil::utf8_to_utf16le(truncated, out);
        REQUIRE(!conv.ok && conv.error_offset == 5, "utf8_to_utf16le must fail with exact offset");
        REQUIRE(out.empty(), "utf8_to_utf16le must clear output on error (no NUL/dirty bytes)");
    }

    // 2. Overlong UTF-8 encoding of '/'.
    {
        const std::string overlong = "ab\xC0\xAF" "cd";
        const auto res = baas::BAASTextUtil::validate_utf8(overlong);
        REQUIRE(!res.ok, "Overlong UTF-8 must fail");
        REQUIRE(res.error_code == "OVERLONG", "Overlong UTF-8 must report OVERLONG");
        REQUIRE(res.error_offset >= 2 && res.error_offset <= 3, "Overlong offset must pinpoint bad sequence");
    }

    // 3. UTF-8 surrogate codepoint U+D800 (ED A0 80).
    {
        const std::string surrogate = "x\xED\xA0\x80y";
        const auto res = baas::BAASTextUtil::validate_utf8(surrogate);
        REQUIRE(!res.ok && res.error_code == "SURROGATE", "UTF-8 surrogate must report SURROGATE");
        REQUIRE(res.error_offset >= 1 && res.error_offset <= 3, "Surrogate error offset must be in range");
    }

    // 4. Lone continuation byte and out-of-range codepoint (> U+10FFFF).
    {
        const std::string lone_cont = "abc\x80";
        const auto res = baas::BAASTextUtil::validate_utf8(lone_cont);
        REQUIRE(!res.ok && res.error_offset == 3 && res.error_code == "TOO_LONG",
                "Lone continuation byte must report TOO_LONG at offset 3");

        const std::string too_large = "\xF4\x90\x80\x80";
        const auto res_large = baas::BAASTextUtil::validate_utf8(too_large);
        REQUIRE(!res_large.ok && res_large.error_code == "TOO_LARGE",
                "Codepoint > U+10FFFF must report TOO_LARGE");
    }

    // 5. UTF-16LE unpaired surrogates.
    {
        std::u16string lone_high = {u'a', u'b', static_cast<char16_t>(0xD83D)};
        const auto res_high = baas::BAASTextUtil::validate_utf16le(lone_high);
        REQUIRE(!res_high.ok && res_high.error_code == "SURROGATE" && res_high.error_offset == 2,
                "Lone high surrogate must fail with SURROGATE at offset 2");

        std::string out = "dirty_sentinel";
        const auto conv = baas::BAASTextUtil::utf16le_to_utf8(lone_high, out);
        REQUIRE(!conv.ok && conv.error_code == "SURROGATE" && conv.error_offset == 2,
                "utf16le_to_utf8 must reject lone high surrogate");
        REQUIRE(out.empty(), "utf16le_to_utf8 must clear output buffer on error");

        std::u16string lone_low = {u'z', static_cast<char16_t>(0xDC00), u'!'};
        const auto res_low = baas::BAASTextUtil::validate_utf16le(lone_low);
        REQUIRE(!res_low.ok && res_low.error_code == "SURROGATE" && res_low.error_offset == 1,
                "Lone low surrogate must fail with SURROGATE at offset 1");

        std::u16string reversed = {static_cast<char16_t>(0xDC00), static_cast<char16_t>(0xD800)};
        const auto res_rev = baas::BAASTextUtil::validate_utf16le(reversed);
        REQUIRE(!res_rev.ok && res_rev.error_code == "SURROGATE" && res_rev.error_offset == 0,
                "Reversed surrogate pair must fail at offset 0");
    }
}

void test_sanitize_utf8_maximal_subparts()
{
    const std::string fffd = "\xEF\xBF\xBD";

    REQUIRE(baas::BAASTextUtil::sanitize_utf8("测试🚀") == "测试🚀",
            "Valid UTF-8 must pass through sanitize_utf8 untouched");

    // Single invalid byte between ASCII.
    REQUIRE(baas::BAASTextUtil::sanitize_utf8(std::string("a\xFF", 2) + "b") == "a" + fffd + "b",
            "Single invalid byte must become one U+FFFD");

    // Truncated 3-byte sequence (E2 82) is a single maximal subpart -> one U+FFFD.
    REQUIRE(baas::BAASTextUtil::sanitize_utf8("\xE2\x82") == fffd,
            "Truncated 3-byte valid prefix must produce one U+FFFD");

    // Truncated 4-byte sequence (F0 9F 9A) is a single maximal subpart -> one U+FFFD.
    REQUIRE(baas::BAASTextUtil::sanitize_utf8("\xF0\x9F\x9A") == fffd,
            "Truncated 4-byte valid prefix must produce one U+FFFD");

    // Overlong 3-byte sequence (E0 80 AF) -> each byte is a 1-byte maximal subpart -> 3 U+FFFD.
    REQUIRE(baas::BAASTextUtil::sanitize_utf8("\xE0\x80\xAF") == fffd + fffd + fffd,
            "Overlong E0 80 AF must produce three U+FFFD maximal subparts");

    // Surrogate (ED A0 80) -> three U+FFFD.
    REQUIRE(baas::BAASTextUtil::sanitize_utf8("\xED\xA0\x80") == fffd + fffd + fffd,
            "UTF-8 surrogate ED A0 80 must produce three U+FFFD maximal subparts");

    // Mixed valid + invalid bytes always produce valid UTF-8.
    const std::string mixed = std::string("prefix_测试_\xC0\xAF\xF0\x9F\x9A_🚀_end");
    const std::string cleaned = baas::BAASTextUtil::sanitize_utf8(mixed);
    REQUIRE(baas::BAASTextUtil::validate_utf8(cleaned).ok,
            "sanitize_utf8 result must always be valid UTF-8");
    REQUIRE(cleaned.find("prefix_测试_") == 0 && cleaned.find("_🚀_end") != std::string::npos,
            "sanitize_utf8 must preserve surrounding valid UTF-8");
}

void test_path_conversions_and_runtime_paths()
{
    ScopedTempDir tmp("baas_text_util_path");

    const std::string unicode_rel = "子目录_测试🚀/文件_αβγ.txt";
    std::filesystem::path rel_path;
    REQUIRE(baas::BAASTextUtil::try_utf8_to_path(unicode_rel, rel_path),
            "try_utf8_to_path must succeed on CJK + Emoji path");
    const std::filesystem::path full_path = tmp.path() / rel_path;
    std::filesystem::create_directories(full_path.parent_path());
    {
        std::ofstream out(full_path, std::ios::binary);
        out << "ok";
    }
    REQUIRE(std::filesystem::is_regular_file(full_path),
            "Filesystem operations on utf8_to_path CJK+Emoji path must succeed");

    const std::string roundtrip_utf8 = baas::BAASTextUtil::path_to_utf8(full_path);
    REQUIRE(baas::BAASTextUtil::validate_utf8(roundtrip_utf8).ok,
            "path_to_utf8 must return valid UTF-8");
    REQUIRE(roundtrip_utf8.find("测试🚀") != std::string::npos &&
                    roundtrip_utf8.find("文件_αβγ.txt") != std::string::npos,
            "path_to_utf8 must preserve CJK and Emoji characters");

    // Invalid UTF-8 path must be rejected cleanly.
    const std::string invalid_utf8 = std::string("bad/\xFF\xFE/path");
    std::filesystem::path rejected = "nonempty";
    REQUIRE(!baas::BAASTextUtil::try_utf8_to_path(invalid_utf8, rejected) && rejected.empty(),
            "try_utf8_to_path must return false and clear output on invalid UTF-8");

    bool threw_value_error = false;
    try {
        (void)baas::BAASTextUtil::utf8_to_path(invalid_utf8);
    } catch (const baas::ValueError& ex) {
        threw_value_error = true;
        const std::string msg(ex.what());
        REQUIRE(msg.find('\xFF') == std::string::npos,
                "ValueError message must not echo raw invalid bytes");
    }
    REQUIRE(threw_value_error, "utf8_to_path must throw ValueError on invalid UTF-8");

#ifdef _WIN32
    // Unpaired UTF-16 surrogate inside a Windows filesystem path must produce sanitized UTF-8.
    std::wstring bad_wide = L"dir_";
    bad_wide.push_back(static_cast<wchar_t>(0xD83D));
    bad_wide += L"_tail";
    const std::string safe_utf8 = baas::BAASTextUtil::path_to_utf8(std::filesystem::path(bad_wide));
    REQUIRE(baas::BAASTextUtil::validate_utf8(safe_utf8).ok &&
                    safe_utf8 == "dir_\xEF\xBF\xBD_tail",
            "path_to_utf8 must safely replace lone UTF-16 surrogates with U+FFFD");
#endif

    // RuntimePaths adb_path alignment with BAASResources.cmake.
    const baas::RuntimePaths rp = baas::RuntimePaths::from_project_dir(tmp.path());
#ifdef _WIN32
    const std::filesystem::path expected_adb =
            tmp.path() / "resource" / "bin" / "Windows" / "platform-tools" / "adb.exe";
#elif defined(__APPLE__)
    const std::filesystem::path expected_adb =
            tmp.path() / "resource" / "bin" / "MacOS" / "platform-tools" / "adb";
#else
    const std::filesystem::path expected_adb =
            tmp.path() / "resource" / "bin" / "Linux" / "platform-tools" / "adb";
#endif
    REQUIRE(rp.adb_path == expected_adb,
            "RuntimePaths::adb_path must align with BAASResources.cmake layout");
    REQUIRE(baas::path_to_utf8(baas::utf8_to_path("测试🚀")) == "测试🚀",
            "RuntimePaths free functions must delegate to BAASTextUtil");
}

void test_sha256_known_vectors()
{
    REQUIRE(baas::BAASTextUtil::sha256_hex("") ==
                    "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855",
            "SHA-256 empty vector mismatch");
    REQUIRE(baas::BAASTextUtil::sha256_hex("abc") ==
                    "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad",
            "SHA-256 'abc' vector mismatch");
    REQUIRE(baas::BAASTextUtil::sha256_hex(
                    "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq") ==
                    "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1",
            "SHA-256 56-byte boundary vector mismatch");
    REQUIRE(baas::BAASTextUtil::sha256_hex(std::string(1000000, 'a')) ==
                    "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0",
            "SHA-256 1M 'a' vector mismatch");
}

void test_string_util_delegation_and_fixes()
{
    std::wstring wide;
    REQUIRE(baas::BAASStringUtil::str2wstr("测试🚀_abc", wide), "str2wstr must succeed");
    std::string back;
    REQUIRE(baas::BAASStringUtil::wstr2str(wide, back) && back == "测试🚀_abc",
            "wstr2str must roundtrip str2wstr losslessly");

    wide = L"stale";
    REQUIRE(!baas::BAASStringUtil::str2wstr(std::string("bad\xFF"), wide) && wide.empty(),
            "str2wstr must return false and clear output on invalid UTF-8");

    // stringSplit fixes.
    std::vector<std::string> parts;
    baas::BAASStringUtil::stringSplit("", ",", parts);
    REQUIRE(parts.empty(), "stringSplit empty string must yield empty vector");
    baas::BAASStringUtil::stringSplit("a,,b,", ",", parts);
    REQUIRE(parts.size() == 4 && parts[0] == "a" && parts[1].empty() &&
                    parts[2] == "b" && parts[3].empty(),
            "stringSplit string-separator must preserve empty fields");
    baas::BAASStringUtil::stringSplit("/emulator/nested/key/", '/', parts);
    REQUIRE(parts.size() == 3 && parts[0] == "emulator" && parts[1] == "nested" && parts[2] == "key",
            "stringSplit char-separator must skip empty leading/trailing segments");

    // stringReplace empty old_str guard.
    std::string repl = "hello";
    baas::BAASStringUtil::stringReplace("", "x", repl);
    REQUIRE(repl == "hello", "stringReplace with empty old_str must be a no-op");
    baas::BAASStringUtil::stringReplace("l", "L", repl);
    REQUIRE(repl == "heLLo", "stringReplace must replace all occurrences");

    // re_find / re_find_all fixes (no capture group + zero-length match safety).
    std::string found;
    baas::BAASStringUtil::re_find("模拟器 127.0.0.1:5555", R"(\d+\.\d+\.\d+\.\d+)", found);
    REQUIRE(found == "127.0.0.1", "re_find without capture group must return match[0]");

    std::vector<std::string> matches;
    baas::BAASStringUtil::re_find_all("a1 b2 c3", R"([a-z]\d)", matches);
    REQUIRE(matches.size() == 3 && matches[0] == "a1" && matches[2] == "c3",
            "re_find_all without capture group must return full matches");

    baas::BAASStringUtil::re_find_all("ab", "a*", matches);
    REQUIRE(!matches.empty(), "re_find_all must not hang on zero-length matches");

    // Numeric/endian helpers.
    REQUIRE(baas::BAASStringUtil::int2hex(27) == "001b", "int2hex mismatch");
    REQUIRE(baas::BAASStringUtil::hex2int("001B", 4) == 27, "hex2int mismatch");
    REQUIRE(baas::BAASStringUtil::format_battle_time_ms(125007) == "02:05.007",
            "format_battle_time_ms mismatch");
}

} // namespace

int main()
{
    try {
        test_utf_roundtrip_ascii_cjk_emoji();
        test_utf_error_offsets_and_clean_output();
        test_sanitize_utf8_maximal_subparts();
        test_path_conversions_and_runtime_paths();
        test_sha256_known_vectors();
        test_string_util_delegation_and_fixes();
        std::cout << "BAASTextUtilTest PASSED all checks.\n";
        return 0;
    } catch (const std::exception& ex) {
        std::cerr << "BAASTextUtilTest FAILED: " << ex.what() << '\n';
        return 1;
    }
}
