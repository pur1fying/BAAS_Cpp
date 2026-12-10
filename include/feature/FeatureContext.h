#ifndef BAAS_CPP_FEATURE_FEATURECONTEXT_H_
#define BAAS_CPP_FEATURE_FEATURECONTEXT_H_

#include <optional>
#include <string>
#include <vector>

#include <opencv2/core/mat.hpp>

#include "BAASTypes.h"
#include "ScreenshotFrame.h"
#include "core_defines.h"

BAAS_NAMESPACE_BEGIN

struct FeatureContext {
    ScreenshotFrame frame;
    std::string image_resource_prefix;
    std::string rgb_feature_key;
    double screen_ratio = 1.0;
    bool show_log = false;

    [[nodiscard]] const cv::Mat& native_image() const noexcept
    {
        return frame.native();
    }

    [[nodiscard]] const cv::Mat& canonical_image() const
    {
        return frame.canonical_1280();
    }

    [[nodiscard]] double effective_screen_ratio() const noexcept
    {
        return !frame.empty() ? frame.screen_ratio() : screen_ratio;
    }
};

struct FeatureMatchResult {
    bool matched = false;
    std::optional<double> max_similarity;
    std::optional<BAASPoint> center;
    std::vector<std::string> log;

    void clear() noexcept
    {
        matched = false;
        max_similarity.reset();
        center.reset();
        log.clear();
    }
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_FEATURE_FEATURECONTEXT_H_
