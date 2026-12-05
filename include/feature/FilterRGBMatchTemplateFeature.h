#ifndef BAAS_CPP_FEATURE_FILTERRGBMATCHTEMPLATEFEATURE_H_
#define BAAS_CPP_FEATURE_FILTERRGBMATCHTEMPLATEFEATURE_H_

#include <memory>
#include <string>

#include <opencv2/opencv.hpp>

#include "BAASExceptions.h"
#include "BAASImageResource.h"
#include "feature/BaseFeature.h"

#define BAAS_FILTER_RGB_MATCH_TEMPLATE_FEATURE 1

BAAS_NAMESPACE_BEGIN

class FilterRGBMatchTemplateFeature : public BaseFeature {
public:
    explicit FilterRGBMatchTemplateFeature(std::unique_ptr<BAASConfig> feature_config);

    bool appear(
            const FeatureContext& context,
            FeatureMatchResult& output
    ) const override;

    void show() const override;

    [[nodiscard]] double self_average_cost(const FeatureContext& context) const override;

    inline void get_template_image(
            const FeatureContext& context,
            BAASImage& out
    ) const
    {
        std::string resource_ptr;
        (void)resource->resolve_key(context.image_resource_prefix, group_name, resource_ptr);
        resource->get(resource_ptr, out);
    }

private:
    std::string template_group;
    std::string template_name;
    std::string group_name;
    cv::Vec3b mean_rgb_diff;
    double threshold = 0.8;
    bool check_mean_rgb = false;
};

class FilterRGBMatchTemplateError : public BAASException {
public:
    explicit FilterRGBMatchTemplateError(const std::string& message)
        : BAASException(message)
    {
    }
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_FEATURE_FILTERRGBMATCHTEMPLATEFEATURE_H_
