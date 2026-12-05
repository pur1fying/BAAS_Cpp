#ifndef BAAS_CPP_FEATURE_FEATURECONTEXT_H_
#define BAAS_CPP_FEATURE_FEATURECONTEXT_H_

#include <optional>
#include <string>
#include <vector>

#include <opencv2/core.hpp>

#include "BAASTypes.h"
#include "core_defines.h"

BAAS_NAMESPACE_BEGIN

struct FeatureContext {
    cv::Mat screenshot;
    std::string image_resource_prefix;
    std::string rgb_feature_key;
    double screen_ratio = 1.0;
    bool show_log = false;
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
