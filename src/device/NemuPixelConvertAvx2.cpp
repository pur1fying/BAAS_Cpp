#include "device/NemuPixelConvert.h"

#include <cstddef>

#include <immintrin.h>

BAAS_NAMESPACE_BEGIN

namespace {

inline void convert_row_scalar_tail(
        const std::uint8_t* src_row,
        std::uint8_t* dst_row,
        int start_x,
        int width
) noexcept
{
    for (int x = start_x; x < width; ++x) {
        const std::size_t s = static_cast<std::size_t>(x) * 4ULL;
        const std::size_t d = static_cast<std::size_t>(x) * 3ULL;
        dst_row[d + 0] = src_row[s + 2];
        dst_row[d + 1] = src_row[s + 1];
        dst_row[d + 2] = src_row[s + 0];
    }
}

} // namespace

void rgba_bottom_up_to_bgr_top_down_avx2(
        const std::uint8_t* src_rgba,
        int width,
        int height,
        cv::Mat& dst_bgr
)
{
    if (src_rgba == nullptr || width <= 0 || height <= 0) {
        dst_bgr.release();
        return;
    }
    if (dst_bgr.rows != height || dst_bgr.cols != width || dst_bgr.type() != CV_8UC3) {
        dst_bgr.create(height, width, CV_8UC3);
    }

    const std::size_t src_stride = static_cast<std::size_t>(width) * 4ULL;

    // In each 128-bit lane, convert 4 RGBA pixels into 12 packed BGR bytes + 4 zero bytes.
    const __m256i shuf_mask = _mm256_setr_epi8(
            2, 1, 0, 6, 5, 4, 10, 9, 8, 14, 13, 12, -1, -1, -1, -1,
            2, 1, 0, 6, 5, 4, 10, 9, 8, 14, 13, 12, -1, -1, -1, -1
    );
    // Pack the 6 valid 32-bit words (24 BGR bytes) contiguously into bytes 0..23.
    const __m256i perm_mask = _mm256_setr_epi32(0, 1, 2, 4, 5, 6, 3, 7);

    // A full 32-byte store is strictly within row bounds whenever >= 32 bytes remain (11 pixels = 33 bytes).
    const int fast_limit = width - 11;
    const int simd_limit = width - 8;

    for (int y = 0; y < height; ++y) {
        const std::uint8_t* src_row = src_rgba + static_cast<std::size_t>(height - 1 - y) * src_stride;
        std::uint8_t* dst_row = dst_bgr.ptr<std::uint8_t>(y);

        int x = 0;
        for (; x <= fast_limit; x += 8) {
            const __m256i rgba = _mm256_loadu_si256(
                    reinterpret_cast<const __m256i*>(src_row + static_cast<std::size_t>(x) * 4ULL)
            );
            const __m256i shuffled = _mm256_shuffle_epi8(rgba, shuf_mask);
            const __m256i packed = _mm256_permutevar8x32_epi32(shuffled, perm_mask);
            _mm256_storeu_si256(
                    reinterpret_cast<__m256i*>(dst_row + static_cast<std::size_t>(x) * 3ULL),
                    packed
            );
        }

        // Handle final 8-pixel chunk without writing past the row boundary (16B + 8B exact stores).
        if (x <= simd_limit) {
            const __m256i rgba = _mm256_loadu_si256(
                    reinterpret_cast<const __m256i*>(src_row + static_cast<std::size_t>(x) * 4ULL)
            );
            const __m256i shuffled = _mm256_shuffle_epi8(rgba, shuf_mask);
            const __m256i packed = _mm256_permutevar8x32_epi32(shuffled, perm_mask);

            std::uint8_t* out = dst_row + static_cast<std::size_t>(x) * 3ULL;
            _mm_storeu_si128(reinterpret_cast<__m128i*>(out), _mm256_castsi256_si128(packed));
            _mm_storel_epi64(reinterpret_cast<__m128i*>(out + 16), _mm256_extracti128_si256(packed, 1));
            x += 8;
        }

        if (x < width) {
            convert_row_scalar_tail(src_row, dst_row, x, width);
        }
    }
}

BAAS_NAMESPACE_END
