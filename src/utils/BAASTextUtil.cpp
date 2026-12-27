#include "utils/BAASTextUtil.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <bcrypt.h>
#endif

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <vector>

#include <simdutf.h>

#include "BAASExceptions.h"

BAAS_NAMESPACE_BEGIN

namespace {

constexpr std::string_view kReplacementCharUtf8 = "\xEF\xBF\xBD";

constexpr std::array<std::uint32_t, 64> kSha256Constants = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u,
    0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
    0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
    0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
    0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
    0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u,
    0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u,
    0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
    0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
};

constexpr std::string_view simdutf_error_name(simdutf::error_code code) noexcept
{
    switch (code) {
        case simdutf::SUCCESS:
            return "SUCCESS";
        case simdutf::HEADER_BITS:
            return "HEADER_BITS";
        case simdutf::TOO_SHORT:
            return "TOO_SHORT";
        case simdutf::TOO_LONG:
            return "TOO_LONG";
        case simdutf::OVERLONG:
            return "OVERLONG";
        case simdutf::TOO_LARGE:
            return "TOO_LARGE";
        case simdutf::SURROGATE:
            return "SURROGATE";
        case simdutf::OUTPUT_BUFFER_TOO_SMALL:
            return "OUTPUT_BUFFER_TOO_SMALL";
        default:
            return "OTHER";
    }
}

constexpr BAASUtfValidationResult to_validation_result(const simdutf::result& res) noexcept
{
    if (res.error == simdutf::SUCCESS) {
        return BAASUtfValidationResult{true, 0, "SUCCESS"};
    }
    return BAASUtfValidationResult{false, res.count, simdutf_error_name(res.error)};
}

constexpr bool is_continuation_byte(std::uint8_t byte) noexcept
{
    return (byte & 0xC0u) == 0x80u;
}

constexpr bool is_high_surrogate(char16_t unit) noexcept
{
    const auto v = static_cast<std::uint16_t>(unit);
    return v >= 0xD800u && v <= 0xDBFFu;
}

// Consume one UTF-8 codepoint or RFC 3629 / Unicode Table 3-7 maximal invalid subpart.
// Returns true if a valid sequence was appended, false if U+FFFD was emitted.
bool sanitize_utf8_step(
        std::string_view input,
        std::size_t& i,
        std::string& out
)
{
    const std::size_t n = input.size();
    const auto b0 = static_cast<std::uint8_t>(input[i]);
    if (b0 <= 0x7Fu) {
        out.push_back(static_cast<char>(b0));
        ++i;
        return true;
    }
    if (b0 >= 0xC2u && b0 <= 0xDFu) {
        if (i + 1 < n && is_continuation_byte(static_cast<std::uint8_t>(input[i + 1]))) {
            out.append(input.data() + i, 2);
            i += 2;
            return true;
        }
        out.append(kReplacementCharUtf8);
        ++i;
        return false;
    }
    if (b0 >= 0xE0u && b0 <= 0xEFu) {
        if (i + 1 < n) {
            const auto b1 = static_cast<std::uint8_t>(input[i + 1]);
            const bool valid_b1 =
                    (b0 == 0xE0u) ? (b1 >= 0xA0u && b1 <= 0xBFu)
                                  : ((b0 == 0xEDu) ? (b1 >= 0x80u && b1 <= 0x9Fu)
                                                   : is_continuation_byte(b1));
            if (valid_b1) {
                if (i + 2 < n && is_continuation_byte(static_cast<std::uint8_t>(input[i + 2]))) {
                    out.append(input.data() + i, 3);
                    i += 3;
                    return true;
                }
                out.append(kReplacementCharUtf8);
                i += 2;
                return false;
            }
        }
        out.append(kReplacementCharUtf8);
        ++i;
        return false;
    }
    if (b0 >= 0xF0u && b0 <= 0xF4u) {
        if (i + 1 < n) {
            const auto b1 = static_cast<std::uint8_t>(input[i + 1]);
            const bool valid_b1 =
                    (b0 == 0xF0u) ? (b1 >= 0x90u && b1 <= 0xBFu)
                                  : ((b0 == 0xF4u) ? (b1 >= 0x80u && b1 <= 0x8Fu)
                                                   : is_continuation_byte(b1));
            if (valid_b1) {
                if (i + 2 < n && is_continuation_byte(static_cast<std::uint8_t>(input[i + 2]))) {
                    if (i + 3 < n && is_continuation_byte(static_cast<std::uint8_t>(input[i + 3]))) {
                        out.append(input.data() + i, 4);
                        i += 4;
                        return true;
                    }
                    out.append(kReplacementCharUtf8);
                    i += 3;
                    return false;
                }
                out.append(kReplacementCharUtf8);
                i += 2;
                return false;
            }
        }
        out.append(kReplacementCharUtf8);
        ++i;
        return false;
    }
    out.append(kReplacementCharUtf8);
    ++i;
    return false;
}

// Rewind error_offset to a safe codepoint boundary strictly before any failing multi-byte sequence.
std::size_t safe_valid_prefix_len(
        const char* data,
        std::size_t error_offset
) noexcept
{
    std::size_t safe = error_offset;
    int stepped = 0;
    while (safe > 0 && stepped < 3 && is_continuation_byte(static_cast<std::uint8_t>(data[safe - 1]))) {
        --safe;
        ++stepped;
    }
    if (safe > 0 && static_cast<std::uint8_t>(data[safe - 1]) >= 0xC0u) {
        --safe;
    }
    return safe;
}

#ifdef _WIN32
void append_codepoint_utf8(
        std::uint32_t cp,
        std::string& out
)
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

std::string sanitize_utf16_to_utf8(std::u16string_view input)
{
    std::string out;
    out.reserve(input.size() * 2);
    std::size_t i = 0;
    while (i < input.size()) {
        const std::uint32_t unit = static_cast<std::uint32_t>(input[i]);
        if (unit >= 0xD800u && unit <= 0xDBFFu) {
            if (i + 1 < input.size()) {
                const std::uint32_t low = static_cast<std::uint32_t>(input[i + 1]);
                if (low >= 0xDC00u && low <= 0xDFFFu) {
                    const std::uint32_t cp =
                            0x10000u + (((unit - 0xD800u) << 10u) | (low - 0xDC00u));
                    append_codepoint_utf8(cp, out);
                    i += 2;
                    continue;
                }
            }
            out.append(kReplacementCharUtf8);
            ++i;
            continue;
        }
        if (unit >= 0xDC00u && unit <= 0xDFFFu) {
            out.append(kReplacementCharUtf8);
            ++i;
            continue;
        }
        append_codepoint_utf8(unit, out);
        ++i;
    }
    return out;
}

struct BCryptSha256Provider {
    BCRYPT_ALG_HANDLE alg = nullptr;
    DWORD object_len = 0;

    BCryptSha256Provider() noexcept
    {
        if (!BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(
                    &alg,
                    BCRYPT_SHA256_ALGORITHM,
                    nullptr,
                    BCRYPT_HASH_REUSABLE_FLAG
            ))) {
            alg = nullptr;
            return;
        }
        DWORD cb_result = 0;
        if (!BCRYPT_SUCCESS(BCryptGetProperty(
                    alg,
                    BCRYPT_OBJECT_LENGTH,
                    reinterpret_cast<PUCHAR>(&object_len),
                    sizeof(object_len),
                    &cb_result,
                    0
            )) || object_len == 0) {
            BCryptCloseAlgorithmProvider(alg, 0);
            alg = nullptr;
            object_len = 0;
        }
    }
};

// Process-lifetime provider (intentionally trivial destructor so thread_local hash handles
// never outlive the algorithm handle during process teardown).
const BCryptSha256Provider& bcrypt_sha256_provider() noexcept
{
    static const BCryptSha256Provider kProvider;
    return kProvider;
}

class ThreadLocalBCryptSha256 {
public:
    ~ThreadLocalBCryptSha256() noexcept
    {
        reset();
    }

    bool compute(
            std::string_view data,
            std::array<std::uint8_t, 32>& digest_out
    ) noexcept
    {
        if (!ensure_hash()) {
            return false;
        }

        constexpr std::size_t kMaxChunk = 0x40000000ULL; // 1 GiB (< ULONG_MAX).
        const auto* ptr = reinterpret_cast<const UCHAR*>(data.data());
        std::size_t offset = 0;
        while (offset < data.size()) {
            const std::size_t chunk = (std::min)(data.size() - offset, kMaxChunk);
            if (!BCRYPT_SUCCESS(BCryptHashData(
                        hash_,
                        const_cast<PUCHAR>(ptr + offset),
                        static_cast<ULONG>(chunk),
                        0
                ))) {
                reset();
                return false;
            }
            offset += chunk;
        }

        if (!BCRYPT_SUCCESS(BCryptFinishHash(
                    hash_,
                    digest_out.data(),
                    static_cast<ULONG>(digest_out.size()),
                    0
            ))) {
            reset();
            return false;
        }
        return true;
    }

private:
    bool ensure_hash() noexcept
    {
        if (hash_ != nullptr) {
            return true;
        }
        const BCryptSha256Provider& provider = bcrypt_sha256_provider();
        if (provider.alg == nullptr || provider.object_len == 0) {
            return false;
        }
        try {
            object_buf_.resize(provider.object_len);
        } catch (...) {
            return false;
        }
        if (!BCRYPT_SUCCESS(BCryptCreateHash(
                    provider.alg,
                    &hash_,
                    object_buf_.data(),
                    static_cast<ULONG>(object_buf_.size()),
                    nullptr,
                    0,
                    BCRYPT_HASH_REUSABLE_FLAG
            ))) {
            hash_ = nullptr;
            return false;
        }
        return true;
    }

    void reset() noexcept
    {
        if (hash_ != nullptr) {
            BCryptDestroyHash(hash_);
            hash_ = nullptr;
        }
    }

    std::vector<UCHAR> object_buf_;
    BCRYPT_HASH_HANDLE hash_ = nullptr;
};
#endif

constexpr std::uint32_t rotr32(
        std::uint32_t x,
        std::uint32_t n
) noexcept
{
    return (x >> n) | (x << (32u - n));
}

void sha256_transform_block(
        std::array<std::uint32_t, 8>& state,
        const std::uint8_t* block
) noexcept
{
    std::array<std::uint32_t, 64> w;
    for (std::size_t i = 0; i < 16; ++i) {
        w[i] = (static_cast<std::uint32_t>(block[i * 4]) << 24u) |
               (static_cast<std::uint32_t>(block[i * 4 + 1]) << 16u) |
               (static_cast<std::uint32_t>(block[i * 4 + 2]) << 8u) |
               static_cast<std::uint32_t>(block[i * 4 + 3]);
    }
    for (std::size_t i = 16; i < 64; ++i) {
        const std::uint32_t s0 = rotr32(w[i - 15], 7u) ^ rotr32(w[i - 15], 18u) ^ (w[i - 15] >> 3u);
        const std::uint32_t s1 = rotr32(w[i - 2], 17u) ^ rotr32(w[i - 2], 19u) ^ (w[i - 2] >> 10u);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }

    std::uint32_t a = state[0];
    std::uint32_t b = state[1];
    std::uint32_t c = state[2];
    std::uint32_t d = state[3];
    std::uint32_t e = state[4];
    std::uint32_t f = state[5];
    std::uint32_t g = state[6];
    std::uint32_t h = state[7];

    for (std::size_t i = 0; i < 64; ++i) {
        const std::uint32_t s1 = rotr32(e, 6u) ^ rotr32(e, 11u) ^ rotr32(e, 25u);
        const std::uint32_t ch = (e & f) ^ ((~e) & g);
        const std::uint32_t temp1 = h + s1 + ch + kSha256Constants[i] + w[i];
        const std::uint32_t s0 = rotr32(a, 2u) ^ rotr32(a, 13u) ^ rotr32(a, 22u);
        const std::uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        const std::uint32_t temp2 = s0 + maj;

        h = g;
        g = f;
        f = e;
        e = d + temp1;
        d = c;
        c = b;
        b = a;
        a = temp1 + temp2;
    }

    state[0] += a;
    state[1] += b;
    state[2] += c;
    state[3] += d;
    state[4] += e;
    state[5] += f;
    state[6] += g;
    state[7] += h;
}

std::array<std::uint8_t, 32> sha256_scalar(std::string_view data) noexcept
{
    std::array<std::uint32_t, 8> state = {
        0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
        0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u,
    };

    const auto* bytes = reinterpret_cast<const std::uint8_t*>(data.data());
    const std::size_t total_len = data.size();
    std::size_t offset = 0;
    while (offset + 64 <= total_len) {
        sha256_transform_block(state, bytes + offset);
        offset += 64;
    }

    std::array<std::uint8_t, 128> tail{};
    const std::size_t rem = total_len - offset;
    if (rem > 0) {
        std::memcpy(tail.data(), bytes + offset, rem);
    }
    tail[rem] = 0x80u;

    const std::size_t padded_bytes = (rem < 56) ? 64u : 128u;
    const std::uint64_t bit_len = static_cast<std::uint64_t>(total_len) * 8ULL;
    for (std::size_t i = 0; i < 8; ++i) {
        tail[padded_bytes - 1 - i] = static_cast<std::uint8_t>((bit_len >> (i * 8u)) & 0xffu);
    }

    sha256_transform_block(state, tail.data());
    if (padded_bytes == 128u) {
        sha256_transform_block(state, tail.data() + 64);
    }

    std::array<std::uint8_t, 32> digest{};
    for (std::size_t i = 0; i < 8; ++i) {
        const std::uint32_t word = state[i];
        digest[i * 4] = static_cast<std::uint8_t>((word >> 24u) & 0xffu);
        digest[i * 4 + 1] = static_cast<std::uint8_t>((word >> 16u) & 0xffu);
        digest[i * 4 + 2] = static_cast<std::uint8_t>((word >> 8u) & 0xffu);
        digest[i * 4 + 3] = static_cast<std::uint8_t>(word & 0xffu);
    }
    return digest;
}

std::string digest_to_hex(const std::array<std::uint8_t, 32>& digest)
{
    constexpr char kHexDigits[] = "0123456789abcdef";
    std::string out(64, '0');
    for (std::size_t i = 0; i < 32; ++i) {
        const std::uint8_t byte = digest[i];
        out[i * 2] = kHexDigits[byte >> 4u];
        out[i * 2 + 1] = kHexDigits[byte & 0x0fu];
    }
    return out;
}

BAASUtfValidationResult utf8_to_path_impl(
        std::string_view utf8,
        std::filesystem::path& out
)
{
    out.clear();
    if (utf8.empty()) {
        return BAASUtfValidationResult{true, 0, "SUCCESS"};
    }
    const std::size_t nul_pos = utf8.find('\0');
    if (nul_pos != std::string_view::npos) {
        return BAASUtfValidationResult{false, nul_pos, "EMBEDDED_NUL"};
    }
#ifdef _WIN32
    static_assert(sizeof(wchar_t) == sizeof(char16_t), "Windows wchar_t must be 16-bit UTF-16LE");
    constexpr std::size_t kStackUnits = 512;
    if (utf8.size() <= kStackUnits) {
        wchar_t stack_buf[kStackUnits];
        const simdutf::result res = simdutf::convert_utf8_to_utf16le_with_errors(
                utf8.data(),
                utf8.size(),
                reinterpret_cast<char16_t*>(stack_buf)
        );
        if (res.error != simdutf::SUCCESS) {
            return to_validation_result(res);
        }
        out = std::filesystem::path(std::wstring(stack_buf, res.count));
        return BAASUtfValidationResult{true, 0, "SUCCESS"};
    }
    std::wstring wide;
    if (utf8.size() > wide.max_size()) {
        return BAASUtfValidationResult{false, 0, "OUTPUT_BUFFER_TOO_SMALL"};
    }
    wide.resize(utf8.size());
    const simdutf::result res = simdutf::convert_utf8_to_utf16le_with_errors(
            utf8.data(),
            utf8.size(),
            reinterpret_cast<char16_t*>(wide.data())
    );
    if (res.error != simdutf::SUCCESS) {
        return to_validation_result(res);
    }
    wide.resize(res.count);
    out = std::filesystem::path(std::move(wide));
    return BAASUtfValidationResult{true, 0, "SUCCESS"};
#else
    const BAASUtfValidationResult res = BAASTextUtil::validate_utf8(utf8);
    if (!res.ok) {
        return res;
    }
    out = std::filesystem::path(std::string(utf8));
    return BAASUtfValidationResult{true, 0, "SUCCESS"};
#endif
}

} // namespace

bool BAASTextUtil::is_valid_utf8(std::string_view input) noexcept
{
    if (input.empty()) {
        return true;
    }
    return simdutf::validate_utf8(input.data(), input.size());
}

BAASUtfValidationResult BAASTextUtil::validate_utf8(std::string_view input) noexcept
{
    if (input.empty()) {
        return BAASUtfValidationResult{true, 0, "SUCCESS"};
    }
    return to_validation_result(simdutf::validate_utf8_with_errors(input.data(), input.size()));
}

BAASUtfValidationResult BAASTextUtil::validate_utf16le(std::u16string_view input) noexcept
{
    if (input.empty()) {
        return BAASUtfValidationResult{true, 0, "SUCCESS"};
    }
    return to_validation_result(simdutf::validate_utf16le_with_errors(input.data(), input.size()));
}

BAASUtfValidationResult BAASTextUtil::utf16le_to_utf8(
        std::u16string_view input,
        std::string& out
)
{
    out.clear();
    if (input.empty()) {
        return BAASUtfValidationResult{true, 0, "SUCCESS"};
    }
    if (input.size() > out.max_size() / 3) {
        return BAASUtfValidationResult{false, 0, "OUTPUT_BUFFER_TOO_SMALL"};
    }

    // Stream through an L1-hot stack buffer so we avoid zero-filling and 3x over-allocation.
    constexpr std::size_t kChunkUnits = 4096;
    char stack_buf[kChunkUnits * 3];

    if (input.size() <= kChunkUnits) {
        const simdutf::result res = simdutf::convert_utf16le_to_utf8_with_errors(
                input.data(),
                input.size(),
                stack_buf
        );
        if (res.error != simdutf::SUCCESS) {
            return to_validation_result(res);
        }
        out.assign(stack_buf, res.count);
        return BAASUtfValidationResult{true, 0, "SUCCESS"};
    }

    out.reserve(input.size());
    std::size_t offset = 0;
    while (offset < input.size()) {
        std::size_t chunk = (std::min)(kChunkUnits, input.size() - offset);
        if (offset + chunk < input.size() && is_high_surrogate(input[offset + chunk - 1])) {
            --chunk;
        }
        const simdutf::result res = simdutf::convert_utf16le_to_utf8_with_errors(
                input.data() + offset,
                chunk,
                stack_buf
        );
        if (res.error != simdutf::SUCCESS) {
            out.clear();
            return BAASUtfValidationResult{false, offset + res.count, simdutf_error_name(res.error)};
        }
        out.append(stack_buf, res.count);
        offset += chunk;
    }
    return BAASUtfValidationResult{true, 0, "SUCCESS"};
}

BAASUtfValidationResult BAASTextUtil::utf8_to_utf16le(
        std::string_view input,
        std::u16string& out
)
{
    out.clear();
    if (input.empty()) {
        return BAASUtfValidationResult{true, 0, "SUCCESS"};
    }
    if (input.size() > out.max_size()) {
        return BAASUtfValidationResult{false, 0, "OUTPUT_BUFFER_TOO_SMALL"};
    }

    constexpr std::size_t kStackUnits = 4096;
    if (input.size() <= kStackUnits) {
        char16_t stack_buf[kStackUnits];
        const simdutf::result res = simdutf::convert_utf8_to_utf16le_with_errors(
                input.data(),
                input.size(),
                stack_buf
        );
        if (res.error != simdutf::SUCCESS) {
            return to_validation_result(res);
        }
        out.assign(stack_buf, res.count);
        return BAASUtfValidationResult{true, 0, "SUCCESS"};
    }

    // Every valid UTF-8 byte sequence of length k yields at most k UTF-16 code units.
    out.resize(input.size());
    const simdutf::result res = simdutf::convert_utf8_to_utf16le_with_errors(
            input.data(),
            input.size(),
            out.data()
    );
    if (res.error != simdutf::SUCCESS) {
        out.clear();
        return to_validation_result(res);
    }
    out.resize(res.count);
    return BAASUtfValidationResult{true, 0, "SUCCESS"};
}

std::string BAASTextUtil::sanitize_utf8(std::string_view input)
{
    if (input.empty()) {
        return {};
    }
    simdutf::result res = simdutf::validate_utf8_with_errors(input.data(), input.size());
    if (res.error == simdutf::SUCCESS) {
        return std::string(input);
    }

    // Chunked SIMD prefix-copy + RFC 3629 / Unicode Table 3-7 maximal-subpart replacement.
    std::string out;
    out.reserve(input.size() + 16);
    const std::size_t n = input.size();
    std::size_t i = 0;

    for (;;) {
        const std::size_t safe = safe_valid_prefix_len(input.data() + i, res.count);
        if (safe > 0) {
            out.append(input.data() + i, safe);
            i += safe;
        }

        // Advance through at most one backed-up valid codepoint and the failing subpart(s).
        while (i < n && sanitize_utf8_step(input, i, out)) {
        }

        // Drain immediate consecutive invalid lead bytes without re-entering SIMD per byte.
        while (i < n) {
            const auto b = static_cast<std::uint8_t>(input[i]);
            if (b <= 0x7Fu || (b >= 0xC2u && b <= 0xF4u)) {
                break;
            }
            out.append(kReplacementCharUtf8);
            ++i;
        }

        if (i >= n) {
            break;
        }

        if (n - i < 16) {
            while (i < n) {
                (void)sanitize_utf8_step(input, i, out);
            }
            break;
        }

        res = simdutf::validate_utf8_with_errors(input.data() + i, n - i);
        if (res.error == simdutf::SUCCESS) {
            out.append(input.data() + i, n - i);
            break;
        }
    }

    return out;
}

bool BAASTextUtil::try_utf8_to_path(
        std::string_view utf8,
        std::filesystem::path& out
)
{
    return utf8_to_path_impl(utf8, out).ok;
}

std::filesystem::path BAASTextUtil::utf8_to_path(std::string_view utf8)
{
    std::filesystem::path out;
    const BAASUtfValidationResult res = utf8_to_path_impl(utf8, out);
    if (!res.ok) {
        throw ValueError(
                "Invalid UTF-8 path at byte offset " + std::to_string(res.error_offset) +
                " (" + std::string(res.error_code) + ")"
        );
    }
    return out;
}

std::string BAASTextUtil::path_to_utf8(const std::filesystem::path& path)
{
    const auto& native = path.native();
    if (native.empty()) {
        return {};
    }
#ifdef _WIN32
    static_assert(sizeof(wchar_t) == sizeof(char16_t), "Windows wchar_t must be 16-bit UTF-16LE");
    const std::u16string_view u16_view(
            reinterpret_cast<const char16_t*>(native.data()),
            native.size()
    );
    std::string out;
    if (utf16le_to_utf8(u16_view, out).ok) {
        return out;
    }
    return sanitize_utf16_to_utf8(u16_view);
#else
    return sanitize_utf8(native);
#endif
}

std::string BAASTextUtil::sha256_hex(std::string_view data)
{
#ifdef _WIN32
    thread_local ThreadLocalBCryptSha256 tl_sha256;
    std::array<std::uint8_t, 32> digest{};
    if (tl_sha256.compute(data, digest)) {
        return digest_to_hex(digest);
    }
#endif
    return digest_to_hex(sha256_scalar(data));
}

BAAS_NAMESPACE_END
