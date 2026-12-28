#ifndef BAAS_CPP_MODULE_AUTO_FIGHT_SCREENSHOT_DATA_ZNCCTEMPLATEMATCHER_H_
#define BAAS_CPP_MODULE_AUTO_FIGHT_SCREENSHOT_DATA_ZNCCTEMPLATEMATCHER_H_

#include <cstddef>
#include <vector>

#include <opencv2/core.hpp>

#include "core_defines.h"

BAAS_NAMESPACE_BEGIN

// Grayscale ZNCC template-matching core shared by SkillNameUpdater and baas_skill_name_benchmark.
// Implementations use portable OpenCV universal intrinsics with scalar tails (baseline ISA only).

// Zero-mean, unit-L2-norm float template.
struct ZnccGrayTemplate {
    int width = 0;
    int height = 0;
    std::vector<float> zero_mean_unit_norm;
};

// One pyramid level of a grayscale slot: u8 pixels, float pixels and 64-bit integral images.
struct ZnccSlotLevel {
    cv::Mat gray_u8;
    cv::Mat gray_f32;
    cv::Mat sum_f64;
    cv::Mat sqsum_f64;
};

struct ZnccHit {
    float score = -2.0f;
    cv::Point loc{0, 0};
};

// Builds gray_f32 and the integral images from level.gray_u8 (must be non-empty CV_8UC1).
void zncc_finalize_level(ZnccSlotLevel& level);

// Returns false (with an empty vector) for empty/non-CV_8UC1 input or zero variance.
bool zncc_build_gray_template(const cv::Mat& gray_u8, ZnccGrayTemplate& out);

// Clamps a top-left search window to valid template positions; an empty window means "search all".
cv::Rect zncc_clamp_search_bounds(int slot_w, int slot_h, int tmpl_w, int tmpl_h, cv::Rect search_bounds) noexcept;

// Un-normalized window variance (sum of squared deviations) from integral images.
double zncc_window_variance(
        const cv::Mat& sum_f64,
        const cv::Mat& sqsum_f64,
        int x,
        int y,
        int w,
        int h,
        double inv_area
) noexcept;

// Dot product of a template with the slot patch starting at slot_base (caller runs cv::vx_cleanup()).
float zncc_dot_patch(
        const float* slot_base,
        std::size_t slot_stride,
        const float* tmpl_ptr,
        int tmpl_w,
        int tmpl_h
) noexcept;

// Best ZNCC peak inside search_bounds. Candidates that cannot beat min_score_hint are pruned
// (a score exactly equal to the hint still survives); the returned score is -2 when none survive.
ZnccHit zncc_match_pruned(
        const ZnccSlotLevel& slot,
        const ZnccGrayTemplate& tmpl,
        cv::Rect search_bounds,
        float min_score_hint
) noexcept;

BAAS_NAMESPACE_END

#endif // BAAS_CPP_MODULE_AUTO_FIGHT_SCREENSHOT_DATA_ZNCCTEMPLATEMATCHER_H_
