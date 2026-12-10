#include "device/NemuPixelConvert.h"

#include <cstddef>

#include <opencv2/core/hal/intrin.hpp>
#include <opencv2/core/utility.hpp>

BAAS_NAMESPACE_BEGIN

namespace {

inline void ensure_bgr_destination(
        int width,
        int height,
        cv::Mat& dst_bgr
)
{
    if (dst_bgr.rows != height || dst_bgr.cols != width || dst_bgr.type() != CV_8UC3) {
        dst_bgr.create(height, width, CV_8UC3);
    }
}

inline void convert_row_scalar(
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

void rgba_bottom_up_to_bgr_top_down_scalar(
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
    ensure_bgr_destination(width, height, dst_bgr);
    const std::size_t src_stride = static_cast<std::size_t>(width) * 4ULL;

    for (int y = 0; y < height; ++y) {
        const std::uint8_t* src_row = src_rgba + static_cast<std::size_t>(height - 1 - y) * src_stride;
        std::uint8_t* dst_row = dst_bgr.ptr<std::uint8_t>(y);
        convert_row_scalar(src_row, dst_row, 0, width);
    }
}

void rgba_bottom_up_to_bgr_top_down_simd128(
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
    ensure_bgr_destination(width, height, dst_bgr);
    const std::size_t src_stride = static_cast<std::size_t>(width) * 4ULL;

#if CV_SIMD
    constexpr int kLanes = cv::v_uint8::nlanes;
    for (int y = 0; y < height; ++y) {
        const std::uint8_t* src_row = src_rgba + static_cast<std::size_t>(height - 1 - y) * src_stride;
        std::uint8_t* dst_row = dst_bgr.ptr<std::uint8_t>(y);

        int x = 0;
        for (; x <= width - kLanes; x += kLanes) {
            cv::v_uint8 c0;
            cv::v_uint8 c1;
            cv::v_uint8 c2;
            cv::v_uint8 c3;
            cv::v_load_deinterleave(src_row + static_cast<std::size_t>(x) * 4ULL, c0, c1, c2, c3);
            cv::v_store_interleave(dst_row + static_cast<std::size_t>(x) * 3ULL, c2, c1, c0);
        }
        if (x < width) {
            convert_row_scalar(src_row, dst_row, x, width);
        }
    }
#else
    rgba_bottom_up_to_bgr_top_down_scalar(src_rgba, width, height, dst_bgr);
#endif
}

void rgba_bottom_up_to_bgr_top_down(
        const std::uint8_t* src_rgba,
        int width,
        int height,
        cv::Mat& dst_bgr
)
{
    if (!cv::useOptimized()) {
        rgba_bottom_up_to_bgr_top_down_scalar(src_rgba, width, height, dst_bgr);
        return;
    }
#ifdef BAAS_NEMU_HAS_AVX2
    static const bool has_avx2 = cv::checkHardwareSupport(CV_CPU_AVX2);
    if (has_avx2) {
        rgba_bottom_up_to_bgr_top_down_avx2(src_rgba, width, height, dst_bgr);
        return;
    }
#endif
    rgba_bottom_up_to_bgr_top_down_simd128(src_rgba, width, height, dst_bgr);
}

BAAS_NAMESPACE_END
