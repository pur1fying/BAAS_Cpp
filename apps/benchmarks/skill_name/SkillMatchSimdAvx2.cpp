#include "SkillMatchCandidates.h"

#include <algorithm>
#include <cmath>
#include <cstdint>

#include <opencv2/core/hal/intrin.hpp>

BAAS_NAMESPACE_BEGIN

namespace {

inline cv::Rect clamp_search_bounds_avx2(
        int slot_w,
        int slot_h,
        int tmpl_w,
        int tmpl_h,
        cv::Rect search_bounds
)
{
    const int max_w = slot_w - tmpl_w + 1;
    const int max_h = slot_h - tmpl_h + 1;
    if (max_w <= 0 || max_h <= 0) {
        return cv::Rect(0, 0, 0, 0);
    }
    if (search_bounds.width <= 0 || search_bounds.height <= 0) {
        return cv::Rect(0, 0, max_w, max_h);
    }
    const int x0 = std::clamp(search_bounds.x, 0, max_w - 1);
    const int y0 = std::clamp(search_bounds.y, 0, max_h - 1);
    const int x1 = std::clamp(search_bounds.x + search_bounds.width, x0 + 1, max_w);
    const int y1 = std::clamp(search_bounds.y + search_bounds.height, y0 + 1, max_h);
    return cv::Rect(x0, y0, x1 - x0, y1 - y0);
}

inline double window_variance_avx2(
        const cv::Mat& sum_f64,
        const cv::Mat& sqsum_f64,
        int x,
        int y,
        int w,
        int h,
        double inv_area
)
{
    const double* sum_top = sum_f64.ptr<double>(y);
    const double* sum_bot = sum_f64.ptr<double>(y + h);
    const double s = sum_bot[x + w] - sum_top[x + w] - sum_bot[x] + sum_top[x];

    const double* sq_top = sqsum_f64.ptr<double>(y);
    const double* sq_bot = sqsum_f64.ptr<double>(y + h);
    const double sq = sq_bot[x + w] - sq_top[x + w] - sq_bot[x] + sq_top[x];

    return sq - (s * s) * inv_area;
}

inline float dot_patch_avx2(
        const float* slot_base,
        std::size_t slot_stride,
        const float* tmpl_ptr,
        int tmpl_w,
        int tmpl_h
)
{
    const int lanes = cv::VTraits<cv::v_float32>::vlanes();
    cv::v_float32 acc0 = cv::vx_setzero_f32();
    cv::v_float32 acc1 = cv::vx_setzero_f32();
    float tail_sum = 0.0f;

    for (int r = 0; r < tmpl_h; ++r) {
        const float* s_row = slot_base + static_cast<std::size_t>(r) * slot_stride;
        const float* t_row = tmpl_ptr + static_cast<std::size_t>(r) * static_cast<std::size_t>(tmpl_w);
        int c = 0;
        for (; c + 2 * lanes <= tmpl_w; c += 2 * lanes) {
            acc0 = cv::v_fma(cv::vx_load(s_row + c), cv::vx_load(t_row + c), acc0);
            acc1 = cv::v_fma(cv::vx_load(s_row + c + lanes), cv::vx_load(t_row + c + lanes), acc1);
        }
        for (; c + lanes <= tmpl_w; c += lanes) {
            acc0 = cv::v_fma(cv::vx_load(s_row + c), cv::vx_load(t_row + c), acc0);
        }
        for (; c < tmpl_w; ++c) {
            tail_sum += s_row[c] * t_row[c];
        }
    }
    return cv::v_reduce_sum(cv::v_add(acc0, acc1)) + tail_sum;
}

} // namespace

ZnccMatchResult match_zncc_spatial_avx2(
        const SlotPreparedGray& slot,
        const NormalizedTemplate& tmpl,
        cv::Rect search_bounds
)
{
    const cv::Rect bounds = clamp_search_bounds_avx2(
            slot.gray_f32.cols, slot.gray_f32.rows, tmpl.width, tmpl.height, search_bounds
    );
    if (bounds.width <= 0 || bounds.height <= 0) {
        return {};
    }

    const std::size_t stride = slot.gray_f32.step1();
    const float* slot_data = slot.gray_f32.ptr<float>(0);
    const float* tmpl_data = tmpl.zero_mean_unit_norm.data();
    const double inv_area = 1.0 / static_cast<double>(tmpl.width * tmpl.height);

    ZnccMatchResult best;
    best.score = -2.0f;

    for (int y = bounds.y; y < bounds.y + bounds.height; ++y) {
        for (int x = bounds.x; x < bounds.x + bounds.width; ++x) {
            const float* patch = slot_data + static_cast<std::size_t>(y) * stride + static_cast<std::size_t>(x);
            const float dot = dot_patch_avx2(patch, stride, tmpl_data, tmpl.width, tmpl.height);
            const double var = window_variance_avx2(slot.sum_f64, slot.sqsum_f64, x, y, tmpl.width, tmpl.height, inv_area);
            const float score = var > 1e-6 ? static_cast<float>(static_cast<double>(dot) / std::sqrt(var)) : 0.0f;
            if (score > best.score) {
                best.score = score;
                best.loc = cv::Point(x, y);
            }
        }
    }
    cv::vx_cleanup();
    return best;
}

float mean_bgr_channel_spread_avx2(const cv::Mat& bgr_roi)
{
    if (bgr_roi.empty() || bgr_roi.type() != CV_8UC3) {
        return 0.0f;
    }
    const int lanes = cv::VTraits<cv::v_uint8>::vlanes();
    std::uint64_t total = 0;
    for (int r = 0; r < bgr_roi.rows; ++r) {
        const auto* row = bgr_roi.ptr<std::uint8_t>(r);
        cv::v_uint32 row_acc = cv::vx_setzero_u32();
        int c = 0;
        for (; c + lanes <= bgr_roi.cols; c += lanes) {
            cv::v_uint8 vb;
            cv::v_uint8 vg;
            cv::v_uint8 vr;
            cv::v_load_deinterleave(row + c * 3, vb, vg, vr);
            const cv::v_uint8 hi = cv::v_max(cv::v_max(vb, vg), vr);
            const cv::v_uint8 lo = cv::v_min(cv::v_min(vb, vg), vr);
            const cv::v_uint8 spread = cv::v_sub(hi, lo);
            cv::v_uint16 s_lo;
            cv::v_uint16 s_hi;
            cv::v_expand(spread, s_lo, s_hi);
            const cv::v_uint16 s16 = cv::v_add(s_lo, s_hi);
            cv::v_uint32 u0;
            cv::v_uint32 u1;
            cv::v_expand(s16, u0, u1);
            row_acc = cv::v_add(row_acc, cv::v_add(u0, u1));
        }
        total += static_cast<std::uint64_t>(cv::v_reduce_sum(row_acc));
        for (; c < bgr_roi.cols; ++c) {
            const std::uint8_t b = row[c * 3 + 0];
            const std::uint8_t g = row[c * 3 + 1];
            const std::uint8_t rv = row[c * 3 + 2];
            total += static_cast<std::uint64_t>(std::max({b, g, rv}) - std::min({b, g, rv}));
        }
    }
    cv::vx_cleanup();
    return static_cast<float>(static_cast<double>(total) / static_cast<double>(bgr_roi.total()));
}

float mean_abs_diff_u8_avx2(const cv::Mat& a, const cv::Mat& b)
{
    if (a.size() != b.size() || a.type() != b.type() || a.depth() != CV_8U) {
        return 255.0f;
    }
    const int bytes_per_row = a.cols * a.channels();
    const int lanes = cv::VTraits<cv::v_uint8>::vlanes();
    std::uint64_t total = 0;
    for (int r = 0; r < a.rows; ++r) {
        const auto* pa = a.ptr<std::uint8_t>(r);
        const auto* pb = b.ptr<std::uint8_t>(r);
        cv::v_uint32 row_acc = cv::vx_setzero_u32();
        int c = 0;
        for (; c + lanes <= bytes_per_row; c += lanes) {
            const cv::v_uint8 diff = cv::v_absdiff(cv::vx_load(pa + c), cv::vx_load(pb + c));
            cv::v_uint16 d_lo;
            cv::v_uint16 d_hi;
            cv::v_expand(diff, d_lo, d_hi);
            const cv::v_uint16 d16 = cv::v_add(d_lo, d_hi);
            cv::v_uint32 u0;
            cv::v_uint32 u1;
            cv::v_expand(d16, u0, u1);
            row_acc = cv::v_add(row_acc, cv::v_add(u0, u1));
        }
        total += static_cast<std::uint64_t>(cv::v_reduce_sum(row_acc));
        for (; c < bytes_per_row; ++c) {
            total += static_cast<std::uint64_t>(pa[c] > pb[c] ? (pa[c] - pb[c]) : (pb[c] - pa[c]));
        }
    }
    cv::vx_cleanup();
    return static_cast<float>(
            static_cast<double>(total) / static_cast<double>(static_cast<std::size_t>(a.rows) * bytes_per_row)
    );
}

BAAS_NAMESPACE_END
