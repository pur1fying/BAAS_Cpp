#ifndef BAAS_CPP_DEVICE_NEMUPIXELCONVERT_H_
#define BAAS_CPP_DEVICE_NEMUPIXELCONVERT_H_

#include <cstdint>

#include <opencv2/core/mat.hpp>

#include "core_defines.h"

BAAS_NAMESPACE_BEGIN

// Scalar reference implementation: converts tightly packed bottom-up RGBA (CV_8UC4)
// into top-down BGR (CV_8UC3) in a single pass.
void rgba_bottom_up_to_bgr_top_down_scalar(
        const std::uint8_t* src_rgba,
        int width,
        int height,
        cv::Mat& dst_bgr
);

// Portable OpenCV Universal Intrinsics implementation (SSE2/NEON/etc.).
void rgba_bottom_up_to_bgr_top_down_simd128(
        const std::uint8_t* src_rgba,
        int width,
        int height,
        cv::Mat& dst_bgr
);

#ifdef BAAS_NEMU_HAS_AVX2
// Dedicated x86_64 AVX2 translation unit implementation (caller must verify AVX2 support).
void rgba_bottom_up_to_bgr_top_down_avx2(
        const std::uint8_t* src_rgba,
        int width,
        int height,
        cv::Mat& dst_bgr
);
#endif

// Runtime-dispatched single-pass fused conversion (AVX2 -> SIMD128 -> scalar).
void rgba_bottom_up_to_bgr_top_down(
        const std::uint8_t* src_rgba,
        int width,
        int height,
        cv::Mat& dst_bgr
);

BAAS_NAMESPACE_END

#endif // BAAS_CPP_DEVICE_NEMUPIXELCONVERT_H_
