#include "utils/BAASStringUtil.h"

#if defined(_FORMAT_)
#error "BAASStringUtil.h must not leak <format>!"
#endif

#include "RuntimePaths.h"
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
#if defined(_WINDOWS_) || defined(_WINSOCK2API_) || defined(__BCRYPT_H__)
#error "BAAS::TextUtil public headers must not leak Win32/Winsock/BCrypt headers!"
#endif

#include <atomic>
#include <chrono>
#include <climits>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <random>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <vector>

#include "BAASExceptions.h"

static_assert(
        std::is_same_v<decltype(baas::BAASUtfValidationResult::error_code), std::string_view>,
        "BAASUtfValidationResult::error_code must be std::string_view for true noexcept"
);
static_assert(
        std::is_trivially_copyable_v<baas::BAASUtfValidationResult>,
        "BAASUtfValidationResult must be trivially copyable"
);
static_assert(noexcept(baas::BAASTextUtil::is_valid_utf8(std::string_view{})));
static_assert(noexcept(baas::BAASTextUtil::validate_utf8(std::string_view{})));
static_assert(noexcept(baas::BAASTextUtil::validate_utf16le(std::u16string_view{})));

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

// Independent Unicode Table 3-7 scalar reference sanitizer for fuzz equivalence testing.
std::string reference_sanitize_utf8(std::string_view input)
{
    constexpr std::string_view kFffd = "\xEF\xBF\xBD";
    auto is_cont = [](std::uint8_t b) noexcept { return (b & 0xC0u) == 0x80u; };
    std::string out;
    out.reserve(input.size() + 16);
    const std::size_t n = input.size();
    std::size_t i = 0;
    while (i < n) {
        const auto b0 = static_cast<std::uint8_t>(input[i]);
        if (b0 <= 0x7Fu) {
            out.push_back(static_cast<char>(b0));
            ++i;
        } else if (b0 >= 0xC2u && b0 <= 0xDFu) {
            if (i + 1 < n && is_cont(static_cast<std::uint8_t>(input[i + 1]))) {
                out.append(input.data() + i, 2);
                i += 2;
            } else {
                out.append(kFffd);
                ++i;
            }
        } else if (b0 >= 0xE0u && b0 <= 0xEFu) {
            bool valid_b1 = false;
            if (i + 1 < n) {
                const auto b1 = static_cast<std::uint8_t>(input[i + 1]);
                valid_b1 = (b0 == 0xE0u) ? (b1 >= 0xA0u && b1 <= 0xBFu)
                                         : ((b0 == 0xEDu) ? (b1 >= 0x80u && b1 <= 0x9Fu)
                                                          : is_cont(b1));
            }
            if (valid_b1) {
                if (i + 2 < n && is_cont(static_cast<std::uint8_t>(input[i + 2]))) {
                    out.append(input.data() + i, 3);
                    i += 3;
                } else {
                    out.append(kFffd);
                    i += 2;
                }
            } else {
                out.append(kFffd);
                ++i;
            }
        } else if (b0 >= 0xF0u && b0 <= 0xF4u) {
            bool valid_b1 = false;
            if (i + 1 < n) {
                const auto b1 = static_cast<std::uint8_t>(input[i + 1]);
                valid_b1 = (b0 == 0xF0u) ? (b1 >= 0x90u && b1 <= 0xBFu)
                                         : ((b0 == 0xF4u) ? (b1 >= 0x80u && b1 <= 0x8Fu)
                                                          : is_cont(b1));
            }
            if (valid_b1) {
                if (i + 2 < n && is_cont(static_cast<std::uint8_t>(input[i + 2]))) {
                    if (i + 3 < n && is_cont(static_cast<std::uint8_t>(input[i + 3]))) {
                        out.append(input.data() + i, 4);
                        i += 4;
                    } else {
                        out.append(kFffd);
                        i += 3;
                    }
                } else {
                    out.append(kFffd);
                    i += 2;
                }
            } else {
                out.append(kFffd);
                ++i;
            }
        } else {
            out.append(kFffd);
            ++i;
        }
    }
    return out;
}

void test_utf_roundtrip_ascii_cjk_emoji()
{
    const std::vector<std::string> samples = {
            "",
            "Hello, BAAS_Cpp 2026!",
            "测试🚀",
            "中文日本語한국어_BlueArchive_🎮🚀✨",
            std::string(200, 'A') + "测试🚀" + std::string(150, 'z'),
            // Large > 4096-unit sample to exercise chunked conversion and surrogate boundaries.
            std::string(4095, 'A') + "🚀" + std::string(5000, 'B') + "测试🎮✨"
    };

    for (const std::string& sample : samples) {
        REQUIRE(baas::BAASTextUtil::is_valid_utf8(sample), "Valid UTF-8 must pass is_valid_utf8");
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

    // UTF-16 chunk boundary (4095/4096) surrogate pair and lone surrogate tests.
    {
        std::u16string cross_pair(4095, u'X');
        cross_pair.push_back(static_cast<char16_t>(0xD83D));
        cross_pair.push_back(static_cast<char16_t>(0xDE80)); // U+1F680 🚀 across chunk boundary
        cross_pair.append(100, u'Y');
        std::string utf8_out;
        const auto res = baas::BAASTextUtil::utf16le_to_utf8(cross_pair, utf8_out);
        REQUIRE(res.ok && utf8_out == std::string(4095, 'X') + "🚀" + std::string(100, 'Y'),
                "UTF-16 chunk boundary surrogate pair must convert losslessly");
    }
    {
        std::u16string cross_lone(4095, u'X');
        cross_lone.push_back(static_cast<char16_t>(0xD83D));
        cross_lone.push_back(u'A');
        std::string utf8_out = "dirty";
        const auto res = baas::BAASTextUtil::utf16le_to_utf8(cross_lone, utf8_out);
        REQUIRE(!res.ok && res.error_code == "SURROGATE" && res.error_offset == 4095 && utf8_out.empty(),
                "Lone high surrogate at UTF-16 chunk boundary must report exact offset 4095");
    }
}

void test_utf_error_offsets_and_clean_output()
{
    // 1. Truncated multi-byte UTF-8 after ASCII prefix.
    {
        const std::string truncated = "hello\xE6\xB5"; // Missing 3rd byte of U+6D4B.
        REQUIRE(!baas::BAASTextUtil::is_valid_utf8(truncated), "Truncated UTF-8 must fail is_valid_utf8");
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

void test_sanitize_utf8_maximal_subparts_and_chunked_fuzz()
{
    const std::string fffd = "\xEF\xBF\xBD";

    REQUIRE(baas::BAASTextUtil::sanitize_utf8("测试🚀") == "测试🚀",
            "Valid UTF-8 must pass through sanitize_utf8 untouched");
    REQUIRE(baas::BAASTextUtil::sanitize_utf8(std::string("a\xFF", 2) + "b") == "a" + fffd + "b",
            "Single invalid byte must become one U+FFFD");
    REQUIRE(baas::BAASTextUtil::sanitize_utf8("\xE2\x82") == fffd,
            "Truncated 3-byte valid prefix must produce one U+FFFD");
    REQUIRE(baas::BAASTextUtil::sanitize_utf8("\xF0\x9F\x9A") == fffd,
            "Truncated 4-byte valid prefix must produce one U+FFFD");
    REQUIRE(baas::BAASTextUtil::sanitize_utf8("\xE0\x80\xAF") == fffd + fffd + fffd,
            "Overlong E0 80 AF must produce three U+FFFD maximal subparts");
    REQUIRE(baas::BAASTextUtil::sanitize_utf8("\xED\xA0\x80") == fffd + fffd + fffd,
            "UTF-8 surrogate ED A0 80 must produce three U+FFFD maximal subparts");

    // Chunked SIMD rewind cases: valid multi-byte codepoints immediately preceding bad bytes.
    const std::vector<std::string> boundary_cases = {
            std::string(4096, 'A') + "\xFF" + std::string(128, 'B'),
            std::string(4096, 'A') + "测试🚀\xFF" + "测试🚀",
            std::string(4096, 'A') + "测试🚀\xED\xA0\x80" + std::string(4096, 'Z'),
            std::string(2048, 'x') + "\xF0\x9F\x9A!" + std::string(2048, 'y'),
            std::string(2048, 'x') + "\xC0\xAF" + "\xE0\x80\xAF" + "\xF4\x90\x80\x80",
            std::string(4096, '\xFF'),
            std::string(4096, '\x80'),
            std::string("prefix_测试_\xC0\xAF\xF0\x9F\x9A_🚀_end")
    };
    for (const std::string& sample : boundary_cases) {
        const std::string actual = baas::BAASTextUtil::sanitize_utf8(sample);
        const std::string expected = reference_sanitize_utf8(sample);
        REQUIRE(actual == expected, "Chunked SIMD sanitize_utf8 must match Table 3-7 reference exactly");
        REQUIRE(baas::BAASTextUtil::is_valid_utf8(actual), "Sanitized output must be valid UTF-8");
        REQUIRE(baas::BAASTextUtil::sanitize_utf8(actual) == actual, "sanitize_utf8 must be idempotent");
    }

    // 5,000-iteration deterministic fuzz against independent Unicode Table 3-7 reference.
    std::mt19937 rng(0xBAA52026u);
    const std::vector<std::string> pieces = {
            "a", "hello_world_0123456789", "测试", "🚀", "\x00",
            "\x80", "\xBF", "\xC0\xAF", "\xC1\xBF", "\xC2", "\xE0\x80\xAF",
            "\xE2\x82", "\xED\xA0\x80", "\xED\xBF\xBF", "\xF0\x80\x80\x80",
            "\xF0\x9F\x9A", "\xF4\x90\x80\x80", "\xFE", "\xFF"
    };
    for (int iter = 0; iter < 5000; ++iter) {
        std::string sample;
        const int parts = static_cast<int>(rng() % 18) + 1;
        for (int p = 0; p < parts; ++p) {
            if ((rng() % 6) == 0) {
                sample.append(static_cast<std::size_t>(rng() % 96), 'A');
            }
            sample.append(pieces[rng() % pieces.size()]);
        }
        const std::string actual = baas::BAASTextUtil::sanitize_utf8(sample);
        const std::string expected = reference_sanitize_utf8(sample);
        REQUIRE(actual == expected, "Fuzzed sanitize_utf8 mismatch at iter " + std::to_string(iter));
        REQUIRE(baas::BAASTextUtil::is_valid_utf8(actual), "Fuzzed sanitized string must be valid UTF-8");
    }
}

void test_path_conversions_nul_rejection_and_runtime_paths()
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

    // Long > 512-byte Unicode path exercises heap fallback in direct wchar_t conversion.
    {
        std::string long_utf8;
        for (int i = 0; i < 60; ++i) {
            long_utf8 += "测试🚀_segment/";
        }
        std::filesystem::path long_path;
        REQUIRE(baas::BAASTextUtil::try_utf8_to_path(long_utf8, long_path),
                "Long >512B UTF-8 path must convert cleanly");
        REQUIRE(baas::BAASTextUtil::path_to_utf8(long_path) == long_utf8,
                "Long >512B UTF-8 path must roundtrip losslessly");
    }

    // Embedded NUL rejection (INFRA-BUG-02).
    {
        const std::string nul_path("secret.txt\0.json", 16);
        std::filesystem::path rejected = "nonempty";
        REQUIRE(!baas::BAASTextUtil::try_utf8_to_path(nul_path, rejected) && rejected.empty(),
                "try_utf8_to_path must reject embedded NUL and clear output");
        REQUIRE(!baas::BAASTextUtil::try_utf8_to_path(std::string_view("\0", 1), rejected),
                "try_utf8_to_path must reject lone NUL byte");

        bool threw_nul = false;
        try {
            (void)baas::BAASTextUtil::utf8_to_path(nul_path);
        } catch (const baas::ValueError& ex) {
            threw_nul = (std::string(ex.what()).find("EMBEDDED_NUL") != std::string::npos);
        }
        REQUIRE(threw_nul, "utf8_to_path must throw ValueError(EMBEDDED_NUL) on embedded NUL");

        bool threw_free = false;
        try {
            (void)baas::utf8_to_path(nul_path);
        } catch (const baas::ValueError&) {
            threw_free = true;
        }
        REQUIRE(threw_free, "baas::utf8_to_path free wrapper must reject embedded NUL");
    }

    // Invalid UTF-8 path must be rejected cleanly.
    {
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
    }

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

    // RuntimePaths full field coverage, normalization, and resolve_project_dir checks.
    const baas::RuntimePaths rp = baas::RuntimePaths::from_project_dir(tmp.path());
    REQUIRE(rp.project_dir == tmp.path(), "RuntimePaths::project_dir mismatch");
    REQUIRE(rp.output_dir == tmp.path() / "output", "RuntimePaths::output_dir mismatch");
    REQUIRE(rp.config_dir == tmp.path() / "config", "RuntimePaths::config_dir mismatch");
    REQUIRE(rp.resource_dir == tmp.path() / "resource", "RuntimePaths::resource_dir mismatch");
    REQUIRE(rp.workflow_dir == tmp.path() / "resource" / "auto_fight_workflow",
            "RuntimePaths::workflow_dir mismatch");
    REQUIRE(rp.ocr_model_dir == tmp.path() / "resource" / "ocr_models",
            "RuntimePaths::ocr_model_dir mismatch");
    REQUIRE(rp.yolo_model_dir == tmp.path() / "resource" / "yolo_models",
            "RuntimePaths::yolo_model_dir mismatch");
    REQUIRE(rp.image_resource_dir == tmp.path() / "resource" / "image",
            "RuntimePaths::image_resource_dir mismatch");
    REQUIRE(rp.feature_dir == tmp.path() / "resource" / "feature",
            "RuntimePaths::feature_dir mismatch");
    REQUIRE(rp.procedure_dir == tmp.path() / "resource" / "procedure",
            "RuntimePaths::procedure_dir mismatch");
    REQUIRE(rp.scrcpy_jar_name == "scrcpy-server.jar", "RuntimePaths::scrcpy_jar_name mismatch");
    REQUIRE(rp.scrcpy_jar_path == tmp.path() / "resource" / "bin" / "scrcpy" / "scrcpy-server.jar",
            "RuntimePaths::scrcpy_jar_path mismatch");
    REQUIRE(rp.scrcpy_jar_remote_dir == std::filesystem::path("/data/local/tmp/scrcpy-server.jar"),
            "RuntimePaths::scrcpy_jar_remote_dir mismatch");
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

    // from_project_dir({}) must align with resolve_project_dir({}) and normalize explicit dirs.
    const std::filesystem::path resolved_default_1 = baas::RuntimePaths::resolve_project_dir({});
    const std::filesystem::path resolved_default_2 = baas::RuntimePaths::resolve_project_dir({});
    REQUIRE(!resolved_default_1.empty() && resolved_default_1 == resolved_default_2,
            "Repeated resolve_project_dir({}) calls must be consistent and non-empty");
    REQUIRE(baas::RuntimePaths::from_project_dir({}).project_dir == resolved_default_1,
            "from_project_dir({}) must resolve via resolve_project_dir({})");

    const std::filesystem::path unnorm = tmp.path() / "a" / ".." / "b";
    const baas::RuntimePaths norm_rp = baas::RuntimePaths::from_project_dir(unnorm);
    REQUIRE(norm_rp.project_dir == (tmp.path() / "b"),
            "from_project_dir must lexically normalize base_dir");
    const std::filesystem::path resolved_explicit = baas::RuntimePaths::resolve_project_dir(unnorm);
    REQUIRE(resolved_explicit.is_absolute() && resolved_explicit == (tmp.path() / "b"),
            "resolve_project_dir(explicit) must return normalized absolute path");
}

void test_sha256_known_vectors_and_thread_safety()
{
    // FIPS 180-4 and padding block boundary vectors (0, 1, 3, 55, 56, 63, 64, 112, 256, 1M).
    REQUIRE(baas::BAASTextUtil::sha256_hex("") ==
                    "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855",
            "SHA-256 empty vector mismatch");
    REQUIRE(baas::BAASTextUtil::sha256_hex(std::string_view("\0", 1)) ==
                    "6e340b9cffb37a989ca544e6bb780a2c78901d3fb33738768511a30617afa01d",
            "SHA-256 single NUL byte vector mismatch");
    REQUIRE(baas::BAASTextUtil::sha256_hex("abc") ==
                    "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad",
            "SHA-256 'abc' vector mismatch");
    REQUIRE(baas::BAASTextUtil::sha256_hex(std::string(55, 'a')) ==
                    "9f4390f8d30c2dd92ec9f095b65e2b9ae9b0a925a5258e241c9f1e910f734318",
            "SHA-256 55-byte boundary vector mismatch");
    REQUIRE(baas::BAASTextUtil::sha256_hex(
                    "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq") ==
                    "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1",
            "SHA-256 56-byte boundary vector mismatch");
    REQUIRE(baas::BAASTextUtil::sha256_hex(std::string(64, 'a')) ==
                    "ffe054fe7ae0cb6dc65c3af9b61d5209f439851db43d0ba5997337df154668eb",
            "SHA-256 64-byte exact block vector mismatch");
    REQUIRE(baas::BAASTextUtil::sha256_hex(
                    "abcdefghbcdefghicdefghijdefghijkefghijklfghijklmghijklmnhijklmno"
                    "ijklmnopjklmnopqklmnopqrlmnopqrsmnopqrstnopqrstu") ==
                    "cf5b16a778af8380036ce59e7b0492370b249b11e8f07a51afac45037afee9d1",
            "SHA-256 112-byte FIPS two-block vector mismatch");
    std::string all_bytes(256, '\0');
    for (std::size_t i = 0; i < 256; ++i) {
        all_bytes[i] = static_cast<char>(i);
    }
    REQUIRE(baas::BAASTextUtil::sha256_hex(all_bytes) ==
                    "40aff2e9d2d8922e47afd4648e6967497158785fbd1da870e7110266bf944880",
            "SHA-256 0x00..0xFF binary vector mismatch");
    REQUIRE(baas::BAASTextUtil::sha256_hex(std::string(1000000, 'a')) ==
                    "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0",
            "SHA-256 1M 'a' vector mismatch");

    // Multi-thread concurrency check for thread-local BCrypt reusable handles.
    std::atomic<int> failures{0};
    std::vector<std::thread> threads;
    for (int t = 0; t < 8; ++t) {
        threads.emplace_back([&]() {
            for (int i = 0; i < 200; ++i) {
                if (baas::BAASTextUtil::sha256_hex("abc") !=
                    "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad") {
                    failures.fetch_add(1);
                }
                if (baas::BAASTextUtil::sha256_hex("") !=
                    "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855") {
                    failures.fetch_add(1);
                }
            }
        });
    }
    for (auto& th : threads) {
        th.join();
    }
    REQUIRE(failures.load() == 0, "Concurrent sha256_hex calls must remain deterministic and race-free");
}

void test_string_util_comprehensive()
{
    // Wide string conversion (short + long > 512B + invalid inputs).
    {
        std::wstring wide;
        REQUIRE(baas::BAASStringUtil::str2wstr("", wide) && wide.empty(), "Empty str2wstr must succeed");
        REQUIRE(baas::BAASStringUtil::str2wstr("测试🚀_abc", wide), "str2wstr must succeed");
        std::string back;
        REQUIRE(baas::BAASStringUtil::wstr2str(wide, back) && back == "测试🚀_abc",
                "wstr2str must roundtrip str2wstr losslessly");

        const std::string long_s = std::string(600, 'A') + "测试🚀" + std::string(200, 'Z');
        REQUIRE(baas::BAASStringUtil::str2wstr(long_s, wide), "Long >512B str2wstr must succeed");
        REQUIRE(baas::BAASStringUtil::wstr2str(wide, back) && back == long_s,
                "Long >512B wstr2str must roundtrip");

        wide = L"stale";
        REQUIRE(!baas::BAASStringUtil::str2wstr(std::string("bad\xFF"), wide) && wide.empty(),
                "str2wstr must return false and clear output on invalid UTF-8");

#ifdef _WIN32
        std::wstring bad_w = {L'a', static_cast<wchar_t>(0xD800), L'b'};
        back = "stale";
        REQUIRE(!baas::BAASStringUtil::wstr2str(bad_w, back) && back.empty(),
                "wstr2str must reject unpaired UTF-16 surrogate and clear output");
#endif
    }

    // stringSplit (both overloads + aliasing).
    {
        std::vector<std::string> parts;
        baas::BAASStringUtil::stringSplit("", ",", parts);
        REQUIRE(parts.empty(), "stringSplit empty string must yield empty vector");
        baas::BAASStringUtil::stringSplit("a,,b,", ",", parts);
        REQUIRE(parts.size() == 4 && parts[0] == "a" && parts[1].empty() &&
                        parts[2] == "b" && parts[3].empty(),
                "stringSplit string-separator must preserve empty fields");
        baas::BAASStringUtil::stringSplit("abc", "", parts);
        REQUIRE(parts.size() == 1 && parts[0] == "abc",
                "stringSplit empty separator must return single element");
        baas::BAASStringUtil::stringSplit("/emulator/nested/key/", '/', parts);
        REQUIRE(parts.size() == 3 && parts[0] == "emulator" && parts[1] == "nested" && parts[2] == "key",
                "stringSplit char-separator must skip empty leading/trailing segments");
        // Aliasing: src lives inside dst.
        parts = {"x,y,z"};
        baas::BAASStringUtil::stringSplit(parts[0], ",", parts);
        REQUIRE(parts.size() == 3 && parts[0] == "x" && parts[2] == "z",
                "stringSplit must handle src aliased to dst element");
    }

    // stringJoin (normal + aliasing INFRA-BUG-11).
    {
        std::string joined = "stale";
        baas::BAASStringUtil::stringJoin({}, ",", joined);
        REQUIRE(joined.empty(), "stringJoin empty vector must clear dst");
        baas::BAASStringUtil::stringJoin({"a", "b", "c"}, "-", joined);
        REQUIRE(joined == "a-b-c", "stringJoin normal join mismatch");

        std::string sep = "-";
        baas::BAASStringUtil::stringJoin({"a", "b", "c"}, sep, sep);
        REQUIRE(sep == "a-b-c", "stringJoin must handle &joiner == &dst aliasing");

        std::vector<std::string> vec = {"first", "second"};
        baas::BAASStringUtil::stringJoin(vec, "-", vec[0]);
        REQUIRE(vec[0] == "first-second", "stringJoin must handle &src[0] == &dst aliasing");
    }

    // stringReplace (empty guard, shrinking, same-len, expanding 64KB linear, aliasing INFRA-BUG-11).
    {
        std::string repl = "hello";
        baas::BAASStringUtil::stringReplace("", "x", repl);
        REQUIRE(repl == "hello", "stringReplace with empty old_str must be a no-op");
        baas::BAASStringUtil::stringReplace("l", "L", repl);
        REQUIRE(repl == "heLLo", "stringReplace same-length mismatch");
        baas::BAASStringUtil::stringReplace("L", "", repl);
        REQUIRE(repl == "heo", "stringReplace deletion mismatch");

        std::string aliased = "x,x,x";
        baas::BAASStringUtil::stringReplace(",", aliased, aliased);
        REQUIRE(aliased == "xx,x,xxx,x,xx", "stringReplace must handle &new_str == &target aliasing");

        std::string self_old = "abc";
        baas::BAASStringUtil::stringReplace(self_old, "XYZ", self_old);
        REQUIRE(self_old == "XYZ", "stringReplace must handle &old_str == &target aliasing");

        std::string big;
        big.reserve(65536);
        for (int i = 0; i < 16384; ++i) {
            big += "a,b,";
        }
        baas::BAASStringUtil::stringReplace(",", ", ", big);
        REQUIRE(big.size() == 65536 + 32768 && big.starts_with("a, b, ") && big.ends_with("a, b, "),
                "64KB expanding stringReplace must produce exact linear result");
    }

    // Regex helpers: anchor preservation (INFRA-BUG-07) & matched capture group (INFRA-BUG-09).
    {
        std::string found;
        baas::BAASStringUtil::re_find("模拟器 127.0.0.1:5555", R"(\d+\.\d+\.\d+\.\d+)", found);
        REQUIRE(found == "127.0.0.1", "re_find without capture group must return match[0]");

        baas::BAASStringUtil::re_find("b", "(a)|(b)", found);
        REQUIRE(found == "b", "re_find alternation must pick matched capture group 2, not empty group 1");

        baas::BAASStringUtil::re_find("y", "(x)?y", found);
        REQUIRE(found == "y", "re_find unmatched optional group must fall back to match[0]");

        baas::BAASStringUtil::re_find("nope", R"(\d+)", found);
        REQUIRE(found.empty(), "re_find must clear dst on no match");

        std::vector<std::string> matches;
        baas::BAASStringUtil::re_find_all("a1 b2 c3", R"([a-z]\d)", matches);
        REQUIRE(matches.size() == 3 && matches[0] == "a1" && matches[2] == "c3",
                "re_find_all without capture group must return full matches");

        baas::BAASStringUtil::re_find_all("abc", "^.", matches);
        REQUIRE(matches.size() == 1 && matches[0] == "a",
                "re_find_all must honor ^ anchor (INFRA-BUG-07)");

        baas::BAASStringUtil::re_find_all("hello", R"(\b\w)", matches);
        REQUIRE(matches.size() == 1 && matches[0] == "h",
                "re_find_all must honor \\b word boundary inside a single word (INFRA-BUG-07)");

        baas::BAASStringUtil::re_find_all("hello world", R"(\b\w)", matches);
        REQUIRE(matches.size() == 2 && matches[0] == "h" && matches[1] == "w",
                "re_find_all must match \\b at each word start");

        baas::BAASStringUtil::re_find_all("a b", "(a)|(b)", matches);
        REQUIRE(matches.size() == 2 && matches[0] == "a" && matches[1] == "b",
                "re_find_all alternation must return each matched group (INFRA-BUG-09)");

        std::vector<std::smatch> smatches;
        const std::string sm_src = "abc";
        baas::BAASStringUtil::re_find_all(sm_src, "^.", smatches);
        REQUIRE(smatches.size() == 1 && smatches[0].str() == "a",
                "re_find_all(smatch) must honor ^ anchor (INFRA-BUG-07)");

        baas::BAASStringUtil::re_find_all("ab", "a*", matches);
        REQUIRE(!matches.empty(), "re_find_all must not hang on zero-length matches");

        REQUIRE(baas::BAASStringUtil::re_match("127.0.0.1:5555", R"(\d+\.\d+\.\d+\.\d+:\d+)"),
                "re_match exact match must succeed");
        REQUIRE(!baas::BAASStringUtil::re_match("prefix 127.0.0.1:5555", R"(\d+\.\d+\.\d+\.\d+:\d+)"),
                "re_match must require full-string match");
    }

    // Numeric / endian helpers & battle time formatting.
    {
        REQUIRE(baas::BAASStringUtil::int2hex(0) == "0000", "int2hex(0) mismatch");
        REQUIRE(baas::BAASStringUtil::int2hex(27) == "001b", "int2hex(27) mismatch");
        REQUIRE(baas::BAASStringUtil::int2hex(0xFFFF) == "ffff", "int2hex(0xFFFF) mismatch");
        REQUIRE(baas::BAASStringUtil::hex2int("001B", 4) == 27, "hex2int mismatch");
        REQUIRE(baas::BAASStringUtil::hex2int("1G2Z", 4) == 1,
                "hex2int must stop at first non-hex character");
        REQUIRE(baas::BAASStringUtil::hex2int("", 4) == 0 && baas::BAASStringUtil::hex2int("FF", 0) == 0,
                "hex2int empty/zero length mismatch");

        REQUIRE(baas::BAASStringUtil::unsignedBinary2int(std::string("\x01\x02", 2), 2) == 0x0102,
                "unsignedBinary2int 2B mismatch");
        REQUIRE(baas::BAASStringUtil::unsignedBinary2int(std::string("\x00\x00\x05\x00", 4), 4) == 0x0500,
                "unsignedBinary2int 4B mismatch");

        const std::string le = baas::BAASStringUtil::changeEndian(0x12345678);
        REQUIRE(le.size() == 4 &&
                        static_cast<std::uint8_t>(le[0]) == 0x78u &&
                        static_cast<std::uint8_t>(le[1]) == 0x56u &&
                        static_cast<std::uint8_t>(le[2]) == 0x34u &&
                        static_cast<std::uint8_t>(le[3]) == 0x12u,
                "changeEndian little-endian byte order mismatch");

        std::string be;
        baas::BAASStringUtil::append_big_endian<std::uint8_t>(be, 0xABu);
        baas::BAASStringUtil::append_big_endian<std::uint16_t>(be, 0x1234u);
        baas::BAASStringUtil::append_big_endian<std::uint32_t>(be, 0x89ABCDEFu);
        REQUIRE(be.size() == 7 &&
                        static_cast<std::uint8_t>(be[0]) == 0xABu &&
                        static_cast<std::uint8_t>(be[1]) == 0x12u &&
                        static_cast<std::uint8_t>(be[2]) == 0x34u &&
                        static_cast<std::uint8_t>(be[3]) == 0x89u &&
                        static_cast<std::uint8_t>(be[6]) == 0xEFu,
                "append_big_endian mismatch");

        REQUIRE(baas::BAASStringUtil::format_battle_time_ms(-10) == "00:00.000",
                "format_battle_time_ms negative clamp mismatch");
        REQUIRE(baas::BAASStringUtil::format_battle_time_ms(INT_MIN) == "00:00.000",
                "format_battle_time_ms INT_MIN clamp mismatch");
        REQUIRE(baas::BAASStringUtil::format_battle_time_ms(0) == "00:00.000",
                "format_battle_time_ms(0) mismatch");
        REQUIRE(baas::BAASStringUtil::format_battle_time_ms(59999) == "00:59.999",
                "format_battle_time_ms(59999) mismatch");
        REQUIRE(baas::BAASStringUtil::format_battle_time_ms(60000) == "01:00.000",
                "format_battle_time_ms(60000) mismatch");
        REQUIRE(baas::BAASStringUtil::format_battle_time_ms(125007) == "02:05.007",
                "format_battle_time_ms(125007) mismatch");
        REQUIRE(baas::BAASStringUtil::format_battle_time_ms(6000000) == "100:00.000",
                "format_battle_time_ms >= 100 min mismatch");
        REQUIRE(baas::BAASStringUtil::format_battle_time_ms(INT_MAX) == "35791:23.647",
                "format_battle_time_ms(INT_MAX) mismatch");
    }
}

} // namespace

int main()
{
    try {
        test_utf_roundtrip_ascii_cjk_emoji();
        test_utf_error_offsets_and_clean_output();
        test_sanitize_utf8_maximal_subparts_and_chunked_fuzz();
        test_path_conversions_nul_rejection_and_runtime_paths();
        test_sha256_known_vectors_and_thread_safety();
        test_string_util_comprehensive();
        std::cout << "BAASTextUtilTest PASSED all checks.\n";
        return 0;
    } catch (const std::exception& ex) {
        std::cerr << "BAASTextUtilTest FAILED: " << ex.what() << '\n';
        return 1;
    }
}
