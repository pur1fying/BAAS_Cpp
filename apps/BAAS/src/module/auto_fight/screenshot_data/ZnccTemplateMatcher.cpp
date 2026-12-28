#include "module/auto_fight/screenshot_data/ZnccTemplateMatcher.h"

#include <algorithm>
#include <cmath>
#include <cstdint>

#include <opencv2/core/hal/intrin.hpp>
#include <opencv2/imgproc.hpp>

BAAS_NAMESPACE_BEGIN

namespace {

inline void dot_patch_2x(
        const float* slot_base,
        std::size_t slot_stride,
        const float* tmpl_ptr,
        int tmpl_w,
        int tmpl_h,
        float& out_dot0,
        float& out_dot1
) noexcept
{
    const int lanes = cv::VTraits<cv::v_float32>::vlanes();
    cv::v_float32 a0 = cv::vx_setzero_f32();
    cv::v_float32 a1 = cv::vx_setzero_f32();
    cv::v_float32 b0 = cv::vx_setzero_f32();
    cv::v_float32 b1 = cv::vx_setzero_f32();
    float tail0 = 0.0f;
    float tail1 = 0.0f;

    for (int r = 0; r < tmpl_h; ++r) {
        const float* s_row = slot_base + static_cast<std::size_t>(r) * slot_stride;
        const float* t_row = tmpl_ptr + static_cast<std::size_t>(r) * static_cast<std::size_t>(tmpl_w);
        int c = 0;
        for (; c + 2 * lanes <= tmpl_w; c += 2 * lanes) {
            const cv::v_float32 tv0 = cv::vx_load(t_row + c);
            const cv::v_float32 tv1 = cv::vx_load(t_row + c + lanes);
            a0 = cv::v_fma(cv::vx_load(s_row + c), tv0, a0);
            b0 = cv::v_fma(cv::vx_load(s_row + c + 1), tv0, b0);
            a1 = cv::v_fma(cv::vx_load(s_row + c + lanes), tv1, a1);
            b1 = cv::v_fma(cv::vx_load(s_row + c + lanes + 1), tv1, b1);
        }
        for (; c + lanes <= tmpl_w; c += lanes) {
            const cv::v_float32 tv0 = cv::vx_load(t_row + c);
            a0 = cv::v_fma(cv::vx_load(s_row + c), tv0, a0);
            b0 = cv::v_fma(cv::vx_load(s_row + c + 1), tv0, b0);
        }
        for (; c < tmpl_w; ++c) {
            const float tv = t_row[c];
            tail0 += s_row[c] * tv;
            tail1 += s_row[c + 1] * tv;
        }
    }
    out_dot0 = cv::v_reduce_sum(cv::v_add(a0, a1)) + tail0;
    out_dot1 = cv::v_reduce_sum(cv::v_add(b0, b1)) + tail1;
}

inline void consider_candidate(
        float dot,
        const ZnccSlotLevel& slot,
        int x,
        int y,
        int tmpl_w,
        int tmpl_h,
        double inv_area,
        double& min_score_sq,
        ZnccHit& best
) noexcept
{
    if (dot <= 0.0f) {
        return;
    }
    const double var = zncc_window_variance(slot.sum_f64, slot.sqsum_f64, x, y, tmpl_w, tmpl_h, inv_area);
    if (var <= 1e-6) {
        return;
    }
    const double d_dot = static_cast<double>(dot);
    if (d_dot * d_dot < min_score_sq * var) {
        return;
    }
    const float score = static_cast<float>(d_dot / std::sqrt(var));
    if (score > best.score) {
        best.score = score;
        best.loc = cv::Point(x, y);
        const double d_score = static_cast<double>(score);
        if (d_score * d_score > min_score_sq) {
            min_score_sq = d_score * d_score;
        }
    }
}

} // namespace

void zncc_finalize_level(ZnccSlotLevel& level)
{
    level.gray_u8.convertTo(level.gray_f32, CV_32F);
    cv::integral(level.gray_u8, level.sum_f64, level.sqsum_f64, CV_64F, CV_64F);
}

bool zncc_build_gray_template(const cv::Mat& gray_u8, ZnccGrayTemplate& out)
{
    out.zero_mean_unit_norm.clear();
    if (gray_u8.empty() || gray_u8.type() != CV_8UC1) {
        out.width = 0;
        out.height = 0;
        return false;
    }
    out.width = gray_u8.cols;
    out.height = gray_u8.rows;
    const std::size_t area = static_cast<std::size_t>(out.width) * static_cast<std::size_t>(out.height);
    out.zero_mean_unit_norm.resize(area);

    double sum = 0.0;
    for (int r = 0; r < out.height; ++r) {
        const auto* src = gray_u8.ptr<std::uint8_t>(r);
        float* dst = out.zero_mean_unit_norm.data() + static_cast<std::size_t>(r) * static_cast<std::size_t>(out.width);
        for (int c = 0; c < out.width; ++c) {
            const float v = static_cast<float>(src[c]);
            dst[c] = v;
            sum += static_cast<double>(v);
        }
    }

    const double mean = sum / static_cast<double>(area);
    double sq_sum = 0.0;
    for (float& v : out.zero_mean_unit_norm) {
        const double centered = static_cast<double>(v) - mean;
        v = static_cast<float>(centered);
        sq_sum += centered * centered;
    }

    if (sq_sum <= 1e-12) {
        out.zero_mean_unit_norm.clear();
        return false;
    }
    const float inv_norm = static_cast<float>(1.0 / std::sqrt(sq_sum));
    for (float& v : out.zero_mean_unit_norm) {
        v *= inv_norm;
    }
    return true;
}

cv::Rect zncc_clamp_search_bounds(int slot_w, int slot_h, int tmpl_w, int tmpl_h, cv::Rect search_bounds) noexcept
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

double zncc_window_variance(
        const cv::Mat& sum_f64,
        const cv::Mat& sqsum_f64,
        int x,
        int y,
        int w,
        int h,
        double inv_area
) noexcept
{
    const double* sum_top = sum_f64.ptr<double>(y);
    const double* sum_bot = sum_f64.ptr<double>(y + h);
    const double s = sum_bot[x + w] - sum_top[x + w] - sum_bot[x] + sum_top[x];

    const double* sq_top = sqsum_f64.ptr<double>(y);
    const double* sq_bot = sqsum_f64.ptr<double>(y + h);
    const double sq = sq_bot[x + w] - sq_top[x + w] - sq_bot[x] + sq_top[x];

    return sq - (s * s) * inv_area;
}

float zncc_dot_patch(
        const float* slot_base,
        std::size_t slot_stride,
        const float* tmpl_ptr,
        int tmpl_w,
        int tmpl_h
) noexcept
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

ZnccHit zncc_match_pruned(
        const ZnccSlotLevel& slot,
        const ZnccGrayTemplate& tmpl,
        cv::Rect search_bounds,
        float min_score_hint
) noexcept
{
    const int tmpl_w = tmpl.width;
    const int tmpl_h = tmpl.height;
    if (tmpl_w <= 0 || tmpl_h <= 0 || slot.gray_f32.empty() ||
        tmpl.zero_mean_unit_norm.size() != static_cast<std::size_t>(tmpl_w) * static_cast<std::size_t>(tmpl_h)) {
        return {};
    }
    const cv::Rect bounds = zncc_clamp_search_bounds(
            slot.gray_f32.cols, slot.gray_f32.rows, tmpl_w, tmpl_h, search_bounds
    );
    if (bounds.width <= 0 || bounds.height <= 0) {
        return {};
    }

    const std::size_t stride = slot.gray_f32.step1();
    const float* slot_data = slot.gray_f32.ptr<float>(0);
    const float* tmpl_data = tmpl.zero_mean_unit_norm.data();
    const double inv_area = 1.0 / (static_cast<double>(tmpl_w) * static_cast<double>(tmpl_h));

    ZnccHit best;
    // Relax the pruning bound slightly so a peak exactly at the caller threshold is never discarded.
    const double hint = std::isfinite(min_score_hint)
            ? (std::max)(0.0, static_cast<double>(min_score_hint) - 1e-5)
            : 0.0;
    double min_score_sq = hint * hint;

    const int x_end = bounds.x + bounds.width;
    const int y_end = bounds.y + bounds.height;
    for (int y = bounds.y; y < y_end; ++y) {
        int x = bounds.x;
        for (; x + 1 < x_end; x += 2) {
            const float* patch = slot_data + static_cast<std::size_t>(y) * stride + static_cast<std::size_t>(x);
            float dot0 = 0.0f;
            float dot1 = 0.0f;
            dot_patch_2x(patch, stride, tmpl_data, tmpl_w, tmpl_h, dot0, dot1);
            consider_candidate(dot0, slot, x, y, tmpl_w, tmpl_h, inv_area, min_score_sq, best);
            consider_candidate(dot1, slot, x + 1, y, tmpl_w, tmpl_h, inv_area, min_score_sq, best);
        }
        if (x < x_end) {
            const float* patch = slot_data + static_cast<std::size_t>(y) * stride + static_cast<std::size_t>(x);
            const float dot = zncc_dot_patch(patch, stride, tmpl_data, tmpl_w, tmpl_h);
            consider_candidate(dot, slot, x, y, tmpl_w, tmpl_h, inv_area, min_score_sq, best);
        }
    }
    cv::vx_cleanup();
    return best;
}

BAAS_NAMESPACE_END
