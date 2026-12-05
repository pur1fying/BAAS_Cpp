#ifndef BAAS_CPP_BENCHMARKS_SKILL_NAME_SKILLMATCHCANDIDATES_H_
#define BAAS_CPP_BENCHMARKS_SKILL_NAME_SKILLMATCHCANDIDATES_H_

#include <cstddef>
#include <vector>

#include <opencv2/core.hpp>

#include "core_defines.h"

BAAS_NAMESPACE_BEGIN

struct NormalizedTemplate {
    int width = 0;
    int height = 0;
    std::vector<float> zero_mean_unit_norm;
};

struct SlotPreparedGray {
    cv::Mat gray_u8;
    cv::Mat gray_f32;
    cv::Mat sum_f64;
    cv::Mat sqsum_f64;
};

struct ZnccMatchResult {
    float score = -1.0f;
    cv::Point loc{0, 0};
};

struct PreFftSlotWorkspace {
    cv::Mat slot_pad;
    cv::Mat slot_spec;
    cv::Mat prod_spec;
    cv::Mat corr_full;
    cv::Mat sum_f64;
    cv::Mat sqsum_f64;
};

class PreFftBank {
public:
    void init(cv::Size slot_size, const std::vector<NormalizedTemplate>& templates);

    void prepare_slot(
            const cv::Mat& gray_u8,
            const cv::Mat& gray_f32,
            PreFftSlotWorkspace& ws
    ) const;

    ZnccMatchResult match_template(
            std::size_t template_idx,
            PreFftSlotWorkspace& ws
    ) const;

    [[nodiscard]] cv::Size dft_size() const noexcept
    {
        return dft_size_;
    }

private:
    cv::Size slot_size_{0, 0};
    cv::Size dft_size_{0, 0};
    std::vector<cv::Mat> template_specs_;
    std::vector<cv::Size> template_sizes_;
};

NormalizedTemplate build_normalized_template(const cv::Mat& gray_u8);

void prepare_slot_gray(
        const cv::Mat& bgr_roi,
        cv::Size target_size,
        SlotPreparedGray& out
);

void prepare_slot_gray_from_u8(
        const cv::Mat& gray_u8,
        SlotPreparedGray& out
);

bool runtime_has_avx2_fma() noexcept;

ZnccMatchResult match_zncc_spatial_scalar(
        const SlotPreparedGray& slot,
        const NormalizedTemplate& tmpl,
        cv::Rect search_bounds = {}
);

ZnccMatchResult match_zncc_spatial_simd128(
        const SlotPreparedGray& slot,
        const NormalizedTemplate& tmpl,
        cv::Rect search_bounds = {}
);

ZnccMatchResult match_zncc_spatial_avx2(
        const SlotPreparedGray& slot,
        const NormalizedTemplate& tmpl,
        cv::Rect search_bounds = {}
);

ZnccMatchResult match_zncc_spatial_dispatch(
        const SlotPreparedGray& slot,
        const NormalizedTemplate& tmpl,
        cv::Rect search_bounds = {}
);

float mean_bgr_channel_spread_scalar(const cv::Mat& bgr_roi);

float mean_bgr_channel_spread_simd128(const cv::Mat& bgr_roi);

float mean_bgr_channel_spread_avx2(const cv::Mat& bgr_roi);

float mean_bgr_channel_spread_dispatch(const cv::Mat& bgr_roi);

float mean_abs_diff_u8_scalar(const cv::Mat& a, const cv::Mat& b);

float mean_abs_diff_u8_simd128(const cv::Mat& a, const cv::Mat& b);

float mean_abs_diff_u8_avx2(const cv::Mat& a, const cv::Mat& b);

float mean_abs_diff_u8_dispatch(const cv::Mat& a, const cv::Mat& b);

BAAS_NAMESPACE_END

#endif // BAAS_CPP_BENCHMARKS_SKILL_NAME_SKILLMATCHCANDIDATES_H_
