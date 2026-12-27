#include "module/auto_fight/screenshot_data/SkillNameUpdater.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include <opencv2/core/hal/intrin.hpp>
#include <opencv2/imgproc.hpp>

#include "config/BAASStaticConfig.h"
#include "log/BAASModuleLogger.h"
#include "utils/BAASImageUtil.h"

BAAS_NAMESPACE_BEGIN

namespace {

const auto kLog = baas_get_logger("autofight.updater.skill_name");

constexpr int kMinHalfScaleDim = 16;
constexpr int kMinQuarterScaleDim = 32;
constexpr int kHalfSearchRadius = 2;
constexpr int kFineSearchRadius = 2;

struct ZnccHit {
    float score = -2.0f;
    cv::Point loc{0, 0};
};

struct SlotGrayPyramid {
    cv::Mat gray_u8;
    cv::Mat gray_f32;
    cv::Mat sum_f64;
    cv::Mat sqsum_f64;
};

struct SkillNameThreadWorkspace {
    SlotGrayPyramid full;
    SlotGrayPyramid half;
    SlotGrayPyramid quarter;
    std::vector<std::uint8_t> appeared_mask;
};

SkillNameThreadWorkspace& thread_workspace() noexcept
{
    thread_local SkillNameThreadWorkspace ws;
    return ws;
}

inline unsigned char clamp_mean_to_u8(double value) noexcept
{
    if (!std::isfinite(value) || value <= 0.0) {
        return 0;
    }
    if (value >= 255.0) {
        return 255;
    }
    return static_cast<unsigned char>(value);
}

inline cv::Rect clamp_search_bounds(
        int slot_w,
        int slot_h,
        int tmpl_w,
        int tmpl_h,
        cv::Rect search_bounds
) noexcept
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

inline float dot_patch_simd_1x(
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

inline void dot_patch_simd_2x(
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

inline void consider_zncc_candidate(
        float dot,
        const SlotGrayPyramid& slot,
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
    const double var = window_variance(slot.sum_f64, slot.sqsum_f64, x, y, tmpl_w, tmpl_h, inv_area);
    if (var <= 1e-6) {
        return;
    }
    const double d_dot = static_cast<double>(dot);
    if (d_dot * d_dot <= min_score_sq * var) {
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

ZnccHit match_zncc_simd(
        const SlotGrayPyramid& slot,
        int tmpl_w,
        int tmpl_h,
        const float* tmpl_data,
        cv::Rect search_bounds,
        float min_score_hint
) noexcept
{
    const cv::Rect bounds = clamp_search_bounds(
            slot.gray_f32.cols, slot.gray_f32.rows, tmpl_w, tmpl_h, search_bounds
    );
    if (bounds.width <= 0 || bounds.height <= 0) {
        return {};
    }

    const std::size_t stride = slot.gray_f32.step1();
    const float* slot_data = slot.gray_f32.ptr<float>(0);
    const double inv_area = 1.0 / static_cast<double>(tmpl_w * tmpl_h);

    ZnccHit best;
    const double hint = min_score_hint > 0.0f ? static_cast<double>(min_score_hint) : 0.0;
    double min_score_sq = hint * hint;

    const int x_end = bounds.x + bounds.width;
    const int y_end = bounds.y + bounds.height;
    for (int y = bounds.y; y < y_end; ++y) {
        int x = bounds.x;
        for (; x + 1 < x_end; x += 2) {
            const float* patch = slot_data + static_cast<std::size_t>(y) * stride + static_cast<std::size_t>(x);
            float dot0 = 0.0f;
            float dot1 = 0.0f;
            dot_patch_simd_2x(patch, stride, tmpl_data, tmpl_w, tmpl_h, dot0, dot1);
            consider_zncc_candidate(dot0, slot, x, y, tmpl_w, tmpl_h, inv_area, min_score_sq, best);
            consider_zncc_candidate(dot1, slot, x + 1, y, tmpl_w, tmpl_h, inv_area, min_score_sq, best);
        }
        if (x < x_end) {
            const float* patch = slot_data + static_cast<std::size_t>(y) * stride + static_cast<std::size_t>(x);
            const float dot = dot_patch_simd_1x(patch, stride, tmpl_data, tmpl_w, tmpl_h);
            consider_zncc_candidate(dot, slot, x, y, tmpl_w, tmpl_h, inv_area, min_score_sq, best);
        }
    }
    cv::vx_cleanup();
    return best;
}

bool build_gray_template(
        const cv::Mat& gray_u8,
        int& out_w,
        int& out_h,
        std::vector<float>& out_vec
)
{
    if (gray_u8.empty() || gray_u8.type() != CV_8UC1) {
        return false;
    }
    out_w = gray_u8.cols;
    out_h = gray_u8.rows;
    const std::size_t area = static_cast<std::size_t>(out_w) * static_cast<std::size_t>(out_h);
    out_vec.resize(area);

    double sum = 0.0;
    for (int r = 0; r < out_h; ++r) {
        const auto* src = gray_u8.ptr<std::uint8_t>(r);
        float* dst = out_vec.data() + static_cast<std::size_t>(r) * static_cast<std::size_t>(out_w);
        for (int c = 0; c < out_w; ++c) {
            const float v = static_cast<float>(src[c]);
            dst[c] = v;
            sum += static_cast<double>(v);
        }
    }

    const double mean = sum / static_cast<double>(area);
    double sq_sum = 0.0;
    for (float& v : out_vec) {
        const double centered = static_cast<double>(v) - mean;
        v = static_cast<float>(centered);
        sq_sum += centered * centered;
    }

    if (sq_sum <= 1e-12) {
        out_vec.clear();
        return false;
    }
    const float inv_norm = static_cast<float>(1.0 / std::sqrt(sq_sum));
    for (float& v : out_vec) {
        v *= inv_norm;
    }
    return true;
}

bool build_bgr_template(
        const cv::Mat& bgr_u8,
        int& out_w,
        int& out_h,
        double& out_inv_norm,
        std::vector<float>& out_vec
)
{
    if (bgr_u8.empty() || bgr_u8.type() != CV_8UC3) {
        return false;
    }
    out_w = bgr_u8.cols;
    out_h = bgr_u8.rows;
    const std::size_t area = static_cast<std::size_t>(out_w) * static_cast<std::size_t>(out_h);
    out_vec.resize(area * 3);

    std::uint64_t sum_b = 0;
    std::uint64_t sum_g = 0;
    std::uint64_t sum_r = 0;
    for (int r = 0; r < out_h; ++r) {
        const auto* src = bgr_u8.ptr<std::uint8_t>(r);
        for (int c = 0; c < out_w; ++c) {
            sum_b += src[c * 3 + 0];
            sum_g += src[c * 3 + 1];
            sum_r += src[c * 3 + 2];
        }
    }

    const double d_area = static_cast<double>(area);
    const double mean_b = static_cast<double>(sum_b) / d_area;
    const double mean_g = static_cast<double>(sum_g) / d_area;
    const double mean_r = static_cast<double>(sum_r) / d_area;

    double sq_sum = 0.0;
    for (int r = 0; r < out_h; ++r) {
        const auto* src = bgr_u8.ptr<std::uint8_t>(r);
        float* dst = out_vec.data() + static_cast<std::size_t>(r) * static_cast<std::size_t>(out_w) * 3;
        for (int c = 0; c < out_w; ++c) {
            const double db = static_cast<double>(src[c * 3 + 0]) - mean_b;
            const double dg = static_cast<double>(src[c * 3 + 1]) - mean_g;
            const double dr = static_cast<double>(src[c * 3 + 2]) - mean_r;
            dst[c * 3 + 0] = static_cast<float>(db);
            dst[c * 3 + 1] = static_cast<float>(dg);
            dst[c * 3 + 2] = static_cast<float>(dr);
            sq_sum += db * db + dg * dg + dr * dr;
        }
    }

    if (sq_sum <= 1e-12) {
        out_vec.clear();
        out_inv_norm = 0.0;
        return false;
    }
    out_inv_norm = 1.0 / std::sqrt(sq_sum);
    return true;
}

bool rgb_within_diff(const cv::Vec3b& a, const cv::Vec3b& b, std::uint8_t max_diff) noexcept
{
    return std::abs(static_cast<int>(a[0]) - static_cast<int>(b[0])) <= max_diff &&
           std::abs(static_cast<int>(a[1]) - static_cast<int>(b[1])) <= max_diff &&
           std::abs(static_cast<int>(a[2]) - static_cast<int>(b[2])) <= max_diff;
}

double eval_bgr_zncc_point(
        const cv::Mat& slot_bgr,
        int x,
        int y,
        int tmpl_w,
        int tmpl_h,
        const float* zero_mean_bgr,
        double tmpl_inv_norm,
        cv::Vec3b& out_mean_rgb
) noexcept
{
    std::uint64_t sum_b = 0;
    std::uint64_t sum_g = 0;
    std::uint64_t sum_r = 0;
    std::uint64_t sq_b = 0;
    std::uint64_t sq_g = 0;
    std::uint64_t sq_r = 0;
    double cov = 0.0;

    for (int r = 0; r < tmpl_h; ++r) {
        const auto* s_row = slot_bgr.ptr<std::uint8_t>(y + r) + static_cast<std::size_t>(x) * 3;
        const float* t_row = zero_mean_bgr + static_cast<std::size_t>(r) * static_cast<std::size_t>(tmpl_w) * 3;
        double row_cov = 0.0;
        for (int c = 0; c < tmpl_w; ++c) {
            const std::uint32_t b = s_row[c * 3 + 0];
            const std::uint32_t g = s_row[c * 3 + 1];
            const std::uint32_t rv = s_row[c * 3 + 2];
            sum_b += b;
            sum_g += g;
            sum_r += rv;
            sq_b += b * b;
            sq_g += g * g;
            sq_r += rv * rv;
            row_cov += static_cast<double>(b) * static_cast<double>(t_row[c * 3 + 0]) +
                       static_cast<double>(g) * static_cast<double>(t_row[c * 3 + 1]) +
                       static_cast<double>(rv) * static_cast<double>(t_row[c * 3 + 2]);
        }
        cov += row_cov;
    }

    const double area = static_cast<double>(tmpl_w * tmpl_h);
    const double mean_b = static_cast<double>(sum_b) / area;
    const double mean_g = static_cast<double>(sum_g) / area;
    const double mean_r = static_cast<double>(sum_r) / area;
    out_mean_rgb = cv::Vec3b{
            clamp_mean_to_u8(mean_r),
            clamp_mean_to_u8(mean_g),
            clamp_mean_to_u8(mean_b)
    };

    const double var_b = static_cast<double>(sq_b) - static_cast<double>(sum_b) * mean_b;
    const double var_g = static_cast<double>(sq_g) - static_cast<double>(sum_g) * mean_g;
    const double var_r = static_cast<double>(sq_r) - static_cast<double>(sum_r) * mean_r;
    const double total_var = var_b + var_g + var_r;
    if (total_var <= 1e-6) {
        return 0.0;
    }
    return cov * tmpl_inv_norm / std::sqrt(total_var);
}

bool is_region_in_bounds(const cv::Mat& img, const BAASRectangle& region) noexcept
{
    return !img.empty() && img.dims == 2 &&
           region.ul.x >= 0 && region.ul.y >= 0 &&
           region.ul.x < region.lr.x && region.ul.y < region.lr.y &&
           region.lr.x <= img.cols && region.lr.y <= img.rows;
}

} // namespace

struct SkillNameUpdater::SlotPreparedContext {
    cv::Mat slot_img;
    SkillNameThreadWorkspace& ws;
    bool gray_u8_ready = false;
    bool half_u8_ready = false;
    bool quarter_ready = false;
    bool half_ready = false;
    bool full_ready = false;
    bool can_half = false;
    bool can_quarter = false;

    SlotPreparedContext(cv::Mat crop, SkillNameThreadWorkspace& workspace)
        : slot_img(std::move(crop)),
          ws(workspace)
    {
        can_half = (slot_img.cols >= kMinHalfScaleDim && slot_img.rows >= kMinHalfScaleDim);
        can_quarter = (slot_img.cols >= kMinQuarterScaleDim && slot_img.rows >= kMinQuarterScaleDim);
    }

    void ensure_gray_u8()
    {
        if (gray_u8_ready) {
            return;
        }
        if (slot_img.type() == CV_8UC3) {
            cv::cvtColor(slot_img, ws.full.gray_u8, cv::COLOR_BGR2GRAY);
        } else if (slot_img.type() == CV_8UC1) {
            if (slot_img.isContinuous()) {
                ws.full.gray_u8 = slot_img;
            } else {
                slot_img.copyTo(ws.full.gray_u8);
            }
        }
        gray_u8_ready = true;
    }

    void ensure_half_u8()
    {
        if (half_u8_ready || !can_half) {
            return;
        }
        ensure_gray_u8();
        const cv::Size half_sz(slot_img.cols / 2, slot_img.rows / 2);
        cv::resize(ws.full.gray_u8, ws.half.gray_u8, half_sz, 0.0, 0.0, cv::INTER_AREA);
        half_u8_ready = true;
    }

    void ensure_quarter()
    {
        if (quarter_ready || !can_quarter) {
            return;
        }
        ensure_half_u8();
        const cv::Size quarter_sz(ws.half.gray_u8.cols / 2, ws.half.gray_u8.rows / 2);
        cv::resize(ws.half.gray_u8, ws.quarter.gray_u8, quarter_sz, 0.0, 0.0, cv::INTER_AREA);
        ws.quarter.gray_u8.convertTo(ws.quarter.gray_f32, CV_32F);
        cv::integral(ws.quarter.gray_u8, ws.quarter.sum_f64, ws.quarter.sqsum_f64, CV_64F, CV_64F);
        quarter_ready = true;
    }

    void ensure_half()
    {
        if (half_ready || !can_half) {
            return;
        }
        ensure_half_u8();
        ws.half.gray_u8.convertTo(ws.half.gray_f32, CV_32F);
        cv::integral(ws.half.gray_u8, ws.half.sum_f64, ws.half.sqsum_f64, CV_64F, CV_64F);
        half_ready = true;
    }

    void ensure_full()
    {
        if (full_ready) {
            return;
        }
        ensure_gray_u8();
        ws.full.gray_u8.convertTo(ws.full.gray_f32, CV_32F);
        cv::integral(ws.full.gray_u8, ws.full.sum_f64, ws.full.sqsum_f64, CV_64F, CV_64F);
        full_ready = true;
    }
};

SkillNameUpdater::SkillNameUpdater(BattleCatalog& catalog)
    : BaseDataUpdater(),
      catalog_(catalog)
{
    const auto cfg = BAASStaticConfig::current_shared();
    if (!cfg) {
        throw RuntimeError("static_config is not initialized.");
    }
    each_skill_match_template_region = cfg->get<std::vector<BAASRectangle>>(
            "/BAAS/auto_fight/Skill/slot/match_template_regions"
    );
    if (static_cast<int>(each_skill_match_template_region.size()) != catalog.slot_count) {
        BAAS_LOG_ERROR(kLog, "slot_region_count_mismatch",
                "region_count", each_skill_match_template_region.size(),
                "slot_count", catalog.slot_count);
        return;
    }
    _threshold = cfg->getDouble("/BAAS/auto_fight/Skill/threshold");
    _rgb_diff = static_cast<std::uint8_t>(cfg->getUInt("/BAAS/auto_fight/Skill/rgb_diff"));
    _init_skill_estimated_match_template_cost(catalog);
    _init_prepared_templates(catalog);
}

UpdaterResult SkillNameUpdater::update(const UpdaterRoundRequest& req)
{
    SkillNameUpdateResult out;
    if (req.frame.empty()) {
        return out;
    }

    const cv::Mat& canonical = req.frame.canonical_1280();
    if (canonical.empty() || (canonical.type() != CV_8UC3 && canonical.type() != CV_8UC1)) {
        return out;
    }

    const std::size_t skill_count = catalog_.all_possible_skills.size();
    auto& ws = thread_workspace();
    ws.appeared_mask.assign(skill_count, 0);
    for (const auto& skill : req.prior_skills) {
        if (skill.index.has_value()) {
            const int idx = skill.index.value();
            if (idx >= 0 && static_cast<std::size_t>(idx) < skill_count) {
                ws.appeared_mask[static_cast<std::size_t>(idx)] = 1;
            }
        }
    }

    const std::size_t slot_limit = (std::min)(
            req.each_slot_possible_templates.size(),
            each_skill_match_template_region.size());

    for (std::size_t i = 0; i < slot_limit; ++i) {
        const BAASRectangle& region = each_skill_match_template_region[i];
        if (!is_region_in_bounds(canonical, region)) {
            continue;
        }

        if (i < req.prior_skills.size() && req.prior_skills[i].index.has_value()) {
            const auto& skill = req.prior_skills[i];
            if (skill.is_active.value_or(false)) {
                continue;
            }
            const int existing_idx = skill.index.value();
            if (existing_idx < 0 ||
                static_cast<std::size_t>(existing_idx) >= skill_count) {
                continue;
            }
            const auto stop_it = req.stop_when_skill_is_activate.find(existing_idx);
            if (stop_it == req.stop_when_skill_is_activate.end() || !stop_it->second) {
                continue;
            }

            SlotPreparedContext slot_ctx(req.frame.crop_canonical_1280(region), ws);
            const auto& raw_actives = catalog_.all_possible_skills[existing_idx].skill_active_templates;
            const auto& prep_actives = prepared_skills_[existing_idx].active_templates;
            const std::size_t count = (std::min)(raw_actives.size(), prep_actives.size());
            for (std::size_t t = 0; t < count; ++t) {
                if (_template_appear(slot_ctx, prep_actives[t], raw_actives[t])) {
                    ws.appeared_mask[static_cast<std::size_t>(existing_idx)] = 1;
                    out.entries.push_back(SkillNameDetectedEntry{
                        static_cast<int>(i), existing_idx, true, true
                    });
                    break;
                }
            }
            continue;
        }

        SlotPreparedContext slot_ctx(req.frame.crop_canonical_1280(region), ws);
        bool found = false;
        for (const int tmp_idx : req.each_slot_possible_templates[i]) {
            if (tmp_idx < 0 ||
                static_cast<std::size_t>(tmp_idx) >= skill_count ||
                ws.appeared_mask[static_cast<std::size_t>(tmp_idx)] != 0) {
                continue;
            }

            const auto& raw_actives = catalog_.all_possible_skills[tmp_idx].skill_active_templates;
            const auto& prep_actives = prepared_skills_[tmp_idx].active_templates;
            const std::size_t act_count = (std::min)(raw_actives.size(), prep_actives.size());
            for (std::size_t t = 0; t < act_count; ++t) {
                if (_template_appear(slot_ctx, prep_actives[t], raw_actives[t])) {
                    ws.appeared_mask[static_cast<std::size_t>(tmp_idx)] = 1;
                    out.entries.push_back(SkillNameDetectedEntry{
                        static_cast<int>(i), tmp_idx, true, false
                    });
                    found = true;
                    break;
                }
            }
            if (found) {
                break;
            }

            const auto& raw_inactives = catalog_.all_possible_skills[tmp_idx].skill_inactive_templates;
            const auto& prep_inactives = prepared_skills_[tmp_idx].inactive_templates;
            const std::size_t inact_count = (std::min)(raw_inactives.size(), prep_inactives.size());
            for (std::size_t t = 0; t < inact_count; ++t) {
                if (_template_appear(slot_ctx, prep_inactives[t], raw_inactives[t])) {
                    ws.appeared_mask[static_cast<std::size_t>(tmp_idx)] = 1;
                    out.entries.push_back(SkillNameDetectedEntry{
                        static_cast<int>(i), tmp_idx, false, false
                    });
                    found = true;
                    break;
                }
            }
            if (found) {
                break;
            }
        }
    }

    return out;
}

double SkillNameUpdater::estimated_time_cost(const UpdaterScheduleFlags& flags) const
{
    double cost = 0.0;
    for (std::size_t i = 0; i < flags.each_slot_possible_templates.size(); ++i) {
        std::size_t tmp_cnt = 0;
        for (const int skill_idx : flags.each_slot_possible_templates[i]) {
            if (skill_idx < 0 ||
                static_cast<std::size_t>(skill_idx) >= catalog_.all_possible_skills.size()) {
                continue;
            }
            tmp_cnt += catalog_.all_possible_skills[skill_idx].skill_active_templates.size() +
                       catalog_.all_possible_skills[skill_idx].skill_inactive_templates.size();
        }
        const double d_tmp_cnt = static_cast<double>(tmp_cnt);
        if (d_tmp_cnt <= 0.0) {
            continue;
        }
        for (std::size_t j = 0; j < flags.each_slot_possible_templates[i].size(); ++j) {
            const int skill_idx = flags.each_slot_possible_templates[i][j];
            if (skill_idx < 0 ||
                static_cast<std::size_t>(skill_idx) >= catalog_.all_possible_skills.size()) {
                continue;
            }
            const double weight = (std::max)(0.0, d_tmp_cnt - static_cast<double>(j)) / d_tmp_cnt;
            for (const auto& tmpl : catalog_.all_possible_skills[skill_idx].skill_active_templates) {
                if (i < tmpl.estimated_match_template_time_cost.size()) {
                    cost += tmpl.estimated_match_template_time_cost[i] * weight;
                }
            }
            for (const auto& tmpl : catalog_.all_possible_skills[skill_idx].skill_inactive_templates) {
                if (i < tmpl.estimated_match_template_time_cost.size()) {
                    cost += tmpl.estimated_match_template_time_cost[i] * weight;
                }
            }
        }
    }
    return cost;
}

std::string SkillNameUpdater::data_name() const
{
    return "SkillName";
}

void SkillNameUpdater::display_data(const BattleSnapshot& snapshot) const
{
    if (!kLog.should_log(BAASLogLevel::TRACE)) {
        return;
    }
    for (std::size_t i = 0; i < snapshot.skills.size(); ++i) {
        const auto& skill = snapshot.skills[i];
        if (!skill.index.has_value() ||
            skill.index.value() < 0 ||
            static_cast<std::size_t>(skill.index.value()) >= catalog_.all_possible_skills.size()) {
            BAAS_LOG_TRACE(kLog, "snapshot.slot", "slot", i, "skill", "unknown");
            continue;
        }
        BAAS_LOG_TRACE(kLog, "snapshot.slot",
                "slot", i,
                "skill", catalog_.all_possible_skills[skill.index.value()].name,
                "active", skill.is_active.value_or(false));
    }
}

void SkillNameUpdater::_init_skill_estimated_match_template_cost(BattleCatalog& catalog)
{
    if (catalog.slot_count <= 0 ||
        each_skill_match_template_region.size() < static_cast<std::size_t>(catalog.slot_count)) {
        return;
    }
    for (auto& skill : catalog.all_possible_skills) {
        for (auto& tmpl : skill.skill_active_templates) {
            tmpl.estimated_match_template_time_cost.resize(static_cast<std::size_t>(catalog.slot_count));
            for (int i = 0; i < catalog.slot_count; ++i) {
                tmpl.estimated_match_template_time_cost[i] = _calc_single_match_template_cost(
                        tmpl.template_image,
                        each_skill_match_template_region[i]
                );
            }
        }

        for (auto& tmpl : skill.skill_inactive_templates) {
            tmpl.estimated_match_template_time_cost.resize(static_cast<std::size_t>(catalog.slot_count));
            for (int i = 0; i < catalog.slot_count; ++i) {
                tmpl.estimated_match_template_time_cost[i] = _calc_single_match_template_cost(
                        tmpl.template_image,
                        each_skill_match_template_region[i]
                );
            }
        }
    }
}

void SkillNameUpdater::_init_prepared_templates(const BattleCatalog& catalog)
{
    auto prepare_one = [](const template_info& raw) -> PreparedSkillTemplate {
        PreparedSkillTemplate out;
        if (raw.template_image.empty()) {
            return out;
        }
        const int type = raw.template_image.type();
        if (type != CV_8UC3 && type != CV_8UC1) {
            return out;
        }

        out.width = raw.template_image.cols;
        out.height = raw.template_image.rows;
        out.source_type = type;
        out.mean_rgb = raw.mean_rgb;

        cv::Mat gray_u8;
        if (type == CV_8UC3) {
            cv::cvtColor(raw.template_image, gray_u8, cv::COLOR_BGR2GRAY);
            out.has_bgr = build_bgr_template(
                    raw.template_image,
                    out.full_bgr.width,
                    out.full_bgr.height,
                    out.full_bgr.inv_norm,
                    out.full_bgr.zero_mean_bgr
            );
        } else {
            gray_u8 = raw.template_image;
        }

        out.has_full_gray = build_gray_template(
                gray_u8,
                out.full_gray.width,
                out.full_gray.height,
                out.full_gray.zero_mean_unit_norm
        );

        if (out.has_full_gray && out.width >= kMinHalfScaleDim && out.height >= kMinHalfScaleDim) {
            cv::Mat half_gray_u8;
            cv::resize(gray_u8, half_gray_u8, cv::Size(out.width / 2, out.height / 2), 0.0, 0.0, cv::INTER_AREA);
            out.has_half = build_gray_template(
                    half_gray_u8,
                    out.half_gray.width,
                    out.half_gray.height,
                    out.half_gray.zero_mean_unit_norm
            );
            if (out.has_half && out.width >= kMinQuarterScaleDim && out.height >= kMinQuarterScaleDim) {
                cv::Mat quarter_gray_u8;
                cv::resize(
                        half_gray_u8,
                        quarter_gray_u8,
                        cv::Size(half_gray_u8.cols / 2, half_gray_u8.rows / 2),
                        0.0,
                        0.0,
                        cv::INTER_AREA
                );
                out.has_quarter = build_gray_template(
                        quarter_gray_u8,
                        out.quarter_gray.width,
                        out.quarter_gray.height,
                        out.quarter_gray.zero_mean_unit_norm
                );
            }
        }

        out.valid = out.has_full_gray || out.has_bgr;
        return out;
    };

    prepared_skills_.clear();
    prepared_skills_.reserve(catalog.all_possible_skills.size());
    for (const auto& skill : catalog.all_possible_skills) {
        PreparedSkillEntry entry;
        entry.active_templates.reserve(skill.skill_active_templates.size());
        for (const auto& tmpl : skill.skill_active_templates) {
            entry.active_templates.push_back(prepare_one(tmpl));
        }
        entry.inactive_templates.reserve(skill.skill_inactive_templates.size());
        for (const auto& tmpl : skill.skill_inactive_templates) {
            entry.inactive_templates.push_back(prepare_one(tmpl));
        }
        prepared_skills_.push_back(std::move(entry));
    }
}

bool SkillNameUpdater::_template_appear(
        SlotPreparedContext& slot_ctx,
        const PreparedSkillTemplate& prepared,
        const template_info& raw_tmp
) const
{
    if (!prepared.valid || slot_ctx.slot_img.empty() ||
        slot_ctx.slot_img.type() != prepared.source_type ||
        prepared.width > slot_ctx.slot_img.cols ||
        prepared.height > slot_ctx.slot_img.rows) {
        return false;
    }

    // Pure-chromatic fallback: template has non-zero BGR variance but zero grayscale variance.
    if (!prepared.has_full_gray) {
        if (raw_tmp.template_image.empty()) {
            return false;
        }
        cv::Mat match_result;
        cv::matchTemplate(slot_ctx.slot_img, raw_tmp.template_image, match_result, cv::TM_CCOEFF_NORMED);
        double max_val = 0.0;
        cv::Point max_loc;
        cv::minMaxLoc(match_result, nullptr, &max_val, nullptr, &max_loc);
        if (max_val < _threshold) {
            return false;
        }
        if (max_loc.x < 0 || max_loc.y < 0 ||
            max_loc.x + prepared.width > slot_ctx.slot_img.cols ||
            max_loc.y + prepared.height > slot_ctx.slot_img.rows) {
            return false;
        }
        const cv::Vec3b matched_mean = BAASImageUtil::get_region_mean_rgb(
                slot_ctx.slot_img,
                cv::Rect(max_loc.x, max_loc.y, prepared.width, prepared.height)
        );
        return rgb_within_diff(matched_mean, prepared.mean_rgb, _rgb_diff);
    }

    // Stage A0: ultra-fast 0.25x grayscale SIMD ZNCC pre-filter for standard templates (>= 32x32).
    cv::Rect half_bounds;
    if (prepared.has_quarter && slot_ctx.can_quarter) {
        slot_ctx.ensure_quarter();
        if (prepared.quarter_gray.width <= slot_ctx.ws.quarter.gray_f32.cols &&
            prepared.quarter_gray.height <= slot_ctx.ws.quarter.gray_f32.rows) {
            const float quarter_thresh = std::clamp(
                    static_cast<float>(_threshold) - 0.30f,
                    0.35f,
                    static_cast<float>(_threshold)
            );
            const ZnccHit quarter = match_zncc_simd(
                    slot_ctx.ws.quarter,
                    prepared.quarter_gray.width,
                    prepared.quarter_gray.height,
                    prepared.quarter_gray.zero_mean_unit_norm.data(),
                    cv::Rect{},
                    quarter_thresh
            );
            if (quarter.score < quarter_thresh) {
                return false;
            }
            const int qx = quarter.loc.x * 2;
            const int qy = quarter.loc.y * 2;
            half_bounds = cv::Rect(
                    qx - kHalfSearchRadius,
                    qy - kHalfSearchRadius,
                    2 * kHalfSearchRadius + 1,
                    2 * kHalfSearchRadius + 1
            );
        }
    }

    // Stage A1: fast 0.5x grayscale SIMD ZNCC pre-filter.
    cv::Rect fine_bounds;
    if (prepared.has_half && slot_ctx.can_half) {
        slot_ctx.ensure_half();
        if (prepared.half_gray.width <= slot_ctx.ws.half.gray_f32.cols &&
            prepared.half_gray.height <= slot_ctx.ws.half.gray_f32.rows) {
            const float coarse_thresh = std::clamp(
                    static_cast<float>(_threshold) - 0.25f,
                    0.35f,
                    static_cast<float>(_threshold)
            );
            const ZnccHit coarse = match_zncc_simd(
                    slot_ctx.ws.half,
                    prepared.half_gray.width,
                    prepared.half_gray.height,
                    prepared.half_gray.zero_mean_unit_norm.data(),
                    half_bounds,
                    coarse_thresh
            );
            if (coarse.score < coarse_thresh) {
                return false;
            }
            const int cx = coarse.loc.x * 2;
            const int cy = coarse.loc.y * 2;
            fine_bounds = cv::Rect(
                    cx - kFineSearchRadius,
                    cy - kFineSearchRadius,
                    2 * kFineSearchRadius + 1,
                    2 * kFineSearchRadius + 1
            );
        }
    }

    // Stage B: localized 1.0x grayscale SIMD ZNCC refinement.
    slot_ctx.ensure_full();
    const float fine_gray_thresh = prepared.has_bgr
            ? (std::max)(0.35f, static_cast<float>(_threshold) - 0.08f)
            : static_cast<float>(_threshold);
    const ZnccHit fine = match_zncc_simd(
            slot_ctx.ws.full,
            prepared.full_gray.width,
            prepared.full_gray.height,
            prepared.full_gray.zero_mean_unit_norm.data(),
            fine_bounds,
            fine_gray_thresh
    );
    if (fine.score < fine_gray_thresh) {
        return false;
    }

    // Stage C: exact 1.0x BGR TM_CCOEFF_NORMED & mean RGB gate at winning peak.
    if (prepared.has_bgr && slot_ctx.slot_img.type() == CV_8UC3) {
        const int max_x = slot_ctx.slot_img.cols - prepared.width;
        const int max_y = slot_ctx.slot_img.rows - prepared.height;
        cv::Vec3b matched_mean{0, 0, 0};
        double best_bgr = eval_bgr_zncc_point(
                slot_ctx.slot_img,
                fine.loc.x,
                fine.loc.y,
                prepared.width,
                prepared.height,
                prepared.full_bgr.zero_mean_bgr.data(),
                prepared.full_bgr.inv_norm,
                matched_mean
        );
        if (best_bgr < _threshold) {
            // Check immediate +-1 px neighbors in case luma and chroma peaks differ by 1 px.
            const int x0 = (std::max)(0, fine.loc.x - 1);
            const int y0 = (std::max)(0, fine.loc.y - 1);
            const int x1 = (std::min)(max_x, fine.loc.x + 1);
            const int y1 = (std::min)(max_y, fine.loc.y + 1);
            for (int ny = y0; ny <= y1; ++ny) {
                for (int nx = x0; nx <= x1; ++nx) {
                    if (nx == fine.loc.x && ny == fine.loc.y) {
                        continue;
                    }
                    cv::Vec3b cand_mean{0, 0, 0};
                    const double cand_bgr = eval_bgr_zncc_point(
                            slot_ctx.slot_img,
                            nx,
                            ny,
                            prepared.width,
                            prepared.height,
                            prepared.full_bgr.zero_mean_bgr.data(),
                            prepared.full_bgr.inv_norm,
                            cand_mean
                    );
                    if (cand_bgr > best_bgr) {
                        best_bgr = cand_bgr;
                        matched_mean = cand_mean;
                    }
                }
            }
        }
        if (best_bgr < _threshold) {
            return false;
        }
        return rgb_within_diff(matched_mean, prepared.mean_rgb, _rgb_diff);
    }

    if (static_cast<double>(fine.score) < _threshold) {
        return false;
    }
    const cv::Vec3b matched_mean = BAASImageUtil::get_region_mean_rgb(
            slot_ctx.slot_img,
            cv::Rect(fine.loc.x, fine.loc.y, prepared.width, prepared.height)
    );
    return rgb_within_diff(matched_mean, prepared.mean_rgb, _rgb_diff);
}

BAAS_NAMESPACE_END
