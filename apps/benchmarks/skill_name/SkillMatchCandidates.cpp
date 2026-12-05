#include "SkillMatchCandidates.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <stdexcept>

#include <opencv2/core/hal/intrin.hpp>
#include <opencv2/imgproc.hpp>

BAAS_NAMESPACE_BEGIN

namespace {

inline cv::Rect clamp_search_bounds(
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

inline double window_variance(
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

inline float dot_patch_simd_generic(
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

NormalizedTemplate build_normalized_template(const cv::Mat& gray_u8)
{
    if (gray_u8.empty() || gray_u8.type() != CV_8UC1) {
        throw std::invalid_argument("build_normalized_template requires non-empty CV_8UC1 image");
    }

    NormalizedTemplate out;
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

    if (sq_sum > 1e-12) {
        const float inv_norm = static_cast<float>(1.0 / std::sqrt(sq_sum));
        for (float& v : out.zero_mean_unit_norm) {
            v *= inv_norm;
        }
    } else {
        std::fill(out.zero_mean_unit_norm.begin(), out.zero_mean_unit_norm.end(), 0.0f);
    }

    return out;
}

void prepare_slot_gray(
        const cv::Mat& bgr_roi,
        cv::Size target_size,
        SlotPreparedGray& out
)
{
    if (target_size.width > 0 && target_size.height > 0 &&
        (bgr_roi.cols != target_size.width || bgr_roi.rows != target_size.height)) {
        cv::Mat full_gray;
        cv::cvtColor(bgr_roi, full_gray, cv::COLOR_BGR2GRAY);
        cv::resize(full_gray, out.gray_u8, target_size, 0.0, 0.0, cv::INTER_AREA);
    } else {
        cv::cvtColor(bgr_roi, out.gray_u8, cv::COLOR_BGR2GRAY);
    }
    prepare_slot_gray_from_u8(out.gray_u8, out);
}

void prepare_slot_gray_from_u8(
        const cv::Mat& gray_u8,
        SlotPreparedGray& out
)
{
    if (&gray_u8 != &out.gray_u8) {
        if (gray_u8.isContinuous()) {
            out.gray_u8 = gray_u8;
        } else {
            gray_u8.copyTo(out.gray_u8);
        }
    }
    out.gray_u8.convertTo(out.gray_f32, CV_32F);
    cv::integral(out.gray_u8, out.sum_f64, out.sqsum_f64, CV_64F, CV_64F);
}

bool runtime_has_avx2_fma() noexcept
{
#ifdef BAAS_SKILL_BENCH_HAS_AVX2
    static const bool supported =
            cv::checkHardwareSupport(CV_CPU_AVX2) && cv::checkHardwareSupport(CV_CPU_FMA3);
    return supported;
#else
    return false;
#endif
}

ZnccMatchResult match_zncc_spatial_scalar(
        const SlotPreparedGray& slot,
        const NormalizedTemplate& tmpl,
        cv::Rect search_bounds
)
{
    const cv::Rect bounds = clamp_search_bounds(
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
            float dot = 0.0f;
            for (int r = 0; r < tmpl.height; ++r) {
                const float* s_row = patch + static_cast<std::size_t>(r) * stride;
                const float* t_row = tmpl_data + static_cast<std::size_t>(r) * static_cast<std::size_t>(tmpl.width);
                for (int c = 0; c < tmpl.width; ++c) {
                    dot += s_row[c] * t_row[c];
                }
            }
            const double var = window_variance(slot.sum_f64, slot.sqsum_f64, x, y, tmpl.width, tmpl.height, inv_area);
            const float score = var > 1e-6 ? static_cast<float>(static_cast<double>(dot) / std::sqrt(var)) : 0.0f;
            if (score > best.score) {
                best.score = score;
                best.loc = cv::Point(x, y);
            }
        }
    }
    return best;
}

ZnccMatchResult match_zncc_spatial_simd128(
        const SlotPreparedGray& slot,
        const NormalizedTemplate& tmpl,
        cv::Rect search_bounds
)
{
    const cv::Rect bounds = clamp_search_bounds(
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
            const float dot = dot_patch_simd_generic(patch, stride, tmpl_data, tmpl.width, tmpl.height);
            const double var = window_variance(slot.sum_f64, slot.sqsum_f64, x, y, tmpl.width, tmpl.height, inv_area);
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

ZnccMatchResult match_zncc_spatial_dispatch(
        const SlotPreparedGray& slot,
        const NormalizedTemplate& tmpl,
        cv::Rect search_bounds
)
{
    if (runtime_has_avx2_fma()) {
        return match_zncc_spatial_avx2(slot, tmpl, search_bounds);
    }
    return match_zncc_spatial_simd128(slot, tmpl, search_bounds);
}

void PreFftBank::init(cv::Size slot_size, const std::vector<NormalizedTemplate>& templates)
{
    slot_size_ = slot_size;
    dft_size_ = cv::Size(
            cv::getOptimalDFTSize(slot_size.width),
            cv::getOptimalDFTSize(slot_size.height)
    );
    template_specs_.clear();
    template_sizes_.clear();
    template_specs_.reserve(templates.size());
    template_sizes_.reserve(templates.size());

    cv::Mat padded(dft_size_.height, dft_size_.width, CV_32F);
    for (const auto& tmpl : templates) {
        padded.setTo(0.0f);
        cv::Mat t_view(tmpl.height, tmpl.width, CV_32F, const_cast<float*>(tmpl.zero_mean_unit_norm.data()));
        t_view.copyTo(padded(cv::Rect(0, 0, tmpl.width, tmpl.height)));
        cv::Mat spec;
        cv::dft(padded, spec, 0, tmpl.height);
        template_specs_.push_back(std::move(spec));
        template_sizes_.emplace_back(tmpl.width, tmpl.height);
    }
}

void PreFftBank::prepare_slot(
        const cv::Mat& gray_u8,
        const cv::Mat& gray_f32,
        PreFftSlotWorkspace& ws
) const
{
    if (ws.slot_pad.size() != dft_size_ || ws.slot_pad.type() != CV_32F) {
        ws.slot_pad.create(dft_size_.height, dft_size_.width, CV_32F);
    }
    ws.slot_pad.setTo(0.0f);
    gray_f32.copyTo(ws.slot_pad(cv::Rect(0, 0, gray_f32.cols, gray_f32.rows)));
    cv::dft(ws.slot_pad, ws.slot_spec, 0, gray_f32.rows);
    cv::integral(gray_u8, ws.sum_f64, ws.sqsum_f64, CV_64F, CV_64F);
}

ZnccMatchResult PreFftBank::match_template(
        std::size_t template_idx,
        PreFftSlotWorkspace& ws
) const
{
    const cv::Size t_size = template_sizes_[template_idx];
    const int res_w = slot_size_.width - t_size.width + 1;
    const int res_h = slot_size_.height - t_size.height + 1;
    if (res_w <= 0 || res_h <= 0) {
        return {};
    }

    cv::mulSpectrums(ws.slot_spec, template_specs_[template_idx], ws.prod_spec, 0, true);
    cv::idft(ws.prod_spec, ws.corr_full, cv::DFT_SCALE | cv::DFT_REAL_OUTPUT, res_h);

    const double inv_area = 1.0 / static_cast<double>(t_size.width * t_size.height);
    ZnccMatchResult best;
    best.score = -2.0f;

    for (int y = 0; y < res_h; ++y) {
        const float* corr_row = ws.corr_full.ptr<float>(y);
        for (int x = 0; x < res_w; ++x) {
            const double var = window_variance(ws.sum_f64, ws.sqsum_f64, x, y, t_size.width, t_size.height, inv_area);
            const float score = var > 1e-6 ? static_cast<float>(static_cast<double>(corr_row[x]) / std::sqrt(var)) : 0.0f;
            if (score > best.score) {
                best.score = score;
                best.loc = cv::Point(x, y);
            }
        }
    }
    return best;
}

float mean_bgr_channel_spread_scalar(const cv::Mat& bgr_roi)
{
    if (bgr_roi.empty() || bgr_roi.type() != CV_8UC3) {
        return 0.0f;
    }
    std::uint64_t total = 0;
    for (int r = 0; r < bgr_roi.rows; ++r) {
        const auto* row = bgr_roi.ptr<std::uint8_t>(r);
        for (int c = 0; c < bgr_roi.cols; ++c) {
            const std::uint8_t b = row[c * 3 + 0];
            const std::uint8_t g = row[c * 3 + 1];
            const std::uint8_t rv = row[c * 3 + 2];
            const std::uint8_t hi = std::max({b, g, rv});
            const std::uint8_t lo = std::min({b, g, rv});
            total += static_cast<std::uint64_t>(hi - lo);
        }
    }
    return static_cast<float>(static_cast<double>(total) / static_cast<double>(bgr_roi.total()));
}

float mean_bgr_channel_spread_simd128(const cv::Mat& bgr_roi)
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

float mean_bgr_channel_spread_dispatch(const cv::Mat& bgr_roi)
{
    if (runtime_has_avx2_fma()) {
        return mean_bgr_channel_spread_avx2(bgr_roi);
    }
    return mean_bgr_channel_spread_simd128(bgr_roi);
}

float mean_abs_diff_u8_scalar(const cv::Mat& a, const cv::Mat& b)
{
    if (a.size() != b.size() || a.type() != b.type() || a.depth() != CV_8U) {
        return 255.0f;
    }
    const int bytes_per_row = a.cols * a.channels();
    std::uint64_t total = 0;
    for (int r = 0; r < a.rows; ++r) {
        const auto* pa = a.ptr<std::uint8_t>(r);
        const auto* pb = b.ptr<std::uint8_t>(r);
        for (int c = 0; c < bytes_per_row; ++c) {
            total += static_cast<std::uint64_t>(pa[c] > pb[c] ? (pa[c] - pb[c]) : (pb[c] - pa[c]));
        }
    }
    return static_cast<float>(
            static_cast<double>(total) / static_cast<double>(static_cast<std::size_t>(a.rows) * bytes_per_row)
    );
}

float mean_abs_diff_u8_simd128(const cv::Mat& a, const cv::Mat& b)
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

float mean_abs_diff_u8_dispatch(const cv::Mat& a, const cv::Mat& b)
{
    if (runtime_has_avx2_fma()) {
        return mean_abs_diff_u8_avx2(a, b);
    }
    return mean_abs_diff_u8_simd128(a, b);
}

#ifndef BAAS_SKILL_BENCH_HAS_AVX2
ZnccMatchResult match_zncc_spatial_avx2(
        const SlotPreparedGray& slot,
        const NormalizedTemplate& tmpl,
        cv::Rect search_bounds
)
{
    return match_zncc_spatial_simd128(slot, tmpl, search_bounds);
}

float mean_bgr_channel_spread_avx2(const cv::Mat& bgr_roi)
{
    return mean_bgr_channel_spread_simd128(bgr_roi);
}

float mean_abs_diff_u8_avx2(const cv::Mat& a, const cv::Mat& b)
{
    return mean_abs_diff_u8_simd128(a, b);
}
#endif

BAAS_NAMESPACE_END
