#include "feature/FilterRGBMatchTemplateFeature.h"

#include <cassert>

#include "log/BAASModuleLogger.h"
#include "utils/BAASImageUtil.h"

BAAS_NAMESPACE_BEGIN

namespace {

const auto kLog = baas_get_logger("feature.filter_rgb_match");

} // namespace

FilterRGBMatchTemplateFeature::FilterRGBMatchTemplateFeature(std::unique_ptr<BAASConfig> feature_config)
    : BaseFeature(std::move(feature_config))
{
    template_group = config->getString("group");
    assert(!template_group.empty());
    template_name = config->getString("name");
    assert(!template_name.empty());
    check_mean_rgb = config->getBool("check_mean_rgb", true);

    if (config->contains("mean_rgb_diff")) {
        if (config->value_type("mean_rgb_diff") != nlohmann::json::value_t::array) {
            throw FilterRGBMatchTemplateError("param mean_rgb_diff should be array");
        }
        unsigned int size = config->get_array_size("mean_rgb_diff");
        if (size != 3) {
            throw FilterRGBMatchTemplateError("length of mean_rgb_diff should be 3 , get " + std::to_string(size));
        }
        for (int i = 0; i < 3; ++i) {
            if (config->value_type("/mean_rgb_diff/" + std::to_string(i)) !=
                nlohmann::json::value_t::number_unsigned) {
                throw FilterRGBMatchTemplateError("mean_rgb_diff value should be unsigned int");
            }
            mean_rgb_diff[i] = config->getUInt8("/mean_rgb_diff/" + std::to_string(i));
        }
    } else {
        mean_rgb_diff = {10, 10, 10};
    }

    if (config->contains("threshold")) {
        if (config->value_type("threshold") != nlohmann::json::value_t::number_float) {
            throw FilterRGBMatchTemplateError("param threshold should be float");
        }
        threshold = config->getDouble("threshold");
    } else {
        threshold = 0.8;
    }
    group_name = template_group + "." + template_name;
}

bool FilterRGBMatchTemplateFeature::get_template_image(
        const FeatureContext& context,
        BAASImage& out
) const
{
    if (resource == nullptr) {
        BAAS_LOG_WARN(
                kLog,
                "feature.template_resource_uninitialized",
                "feature",
                name,
                "group_name",
                group_name
        );
        return false;
    }
    std::string resource_ptr;
    if (!resource->resolve_key(context.image_resource_prefix, group_name, resource_ptr)) {
        BAAS_LOG_WARN(
                kLog,
                "feature.template_missing",
                "feature",
                name,
                "key",
                resource_ptr
        );
        return false;
    }
    try {
        resource->get(resource_ptr, out);
    } catch (const GetResourceError&) {
        BAAS_LOG_WARN(
                kLog,
                "feature.template_missing",
                "feature",
                name,
                "key",
                resource_ptr
        );
        return false;
    }
    return !out.image.empty();
}

bool FilterRGBMatchTemplateFeature::appear(
        const FeatureContext& context,
        FeatureMatchResult& output
) const
{
    output.clear();

    BAASImage template_image;
    if (!get_template_image(context, template_image)) {
        if (context.show_log) {
            output.log.emplace_back("Template Image is missing or empty, Quit.");
        }
        return false;
    }

    const cv::Mat& image = context.canonical_image();
    if (image.empty()) {
        if (context.show_log) {
            output.log.emplace_back("Screenshot is empty, Quit.");
        }
        return false;
    }

    const int dir = (image.cols > image.rows) ? 0 : 1;
    if (template_image.direction != dir) {
        if (context.show_log) {
            output.log.emplace_back("Template image and screenshot direction not match, Quit.");
        }
        return false;
    }

    cv::Mat cropped = BAASImageUtil::crop(image, template_image.region);
    cv::Mat computed_mask;
    const cv::Mat& mask = template_image.has_non_black_cache
            ? template_image.non_black_mask
            : (BAASImageUtil::gen_not_black_region_mask(template_image.image, computed_mask), computed_mask);
    cv::Mat filtered;
    cv::bitwise_and(cropped, cropped, filtered, mask);

    if (check_mean_rgb) {
        const cv::Vec3b cropped_diff = BAASImageUtil::get_region_not_black_mean_rgb(filtered);
        const cv::Vec3b template_diff = template_image.has_non_black_cache
                ? template_image.non_black_mean_rgb
                : BAASImageUtil::get_region_not_black_mean_rgb(template_image.image);
        if (context.show_log) {
            output.log.push_back(
                    "Screenshot Mean RGB  : [\t" + std::to_string(cropped_diff[0]) + " ,\t" +
                    std::to_string(cropped_diff[1]) + " ,\t" + std::to_string(cropped_diff[2]) + " ]"
            );
            output.log.push_back(
                    "Template   Mean RGB  : [\t" + std::to_string(template_diff[0]) + " ,\t" +
                    std::to_string(template_diff[1]) + " ,\t" + std::to_string(template_diff[2]) + " ]"
            );
        }
        const cv::Vec3b diff = BAASImageUtil::calc_abs_diff(cropped_diff, template_diff);
        if (diff[0] > mean_rgb_diff[0] || diff[1] > mean_rgb_diff[1] || diff[2] > mean_rgb_diff[2]) {
            if (context.show_log) {
                output.log.emplace_back("RGB diff too large, Quit.");
            }
            return false;
        }
    }

    cv::Mat result;
    cv::matchTemplate(filtered, template_image.image, result, cv::TM_CCOEFF_NORMED);

    double min_val = 0.0;
    double max_val = 0.0;
    cv::Point min_loc;
    cv::Point max_loc;
    cv::minMaxLoc(result, &min_val, &max_val, &min_loc, &max_loc);

    if (context.show_log) {
        output.log.emplace_back("Match Template Result : ");
        output.log.push_back("Max Similarity : " + std::to_string(max_val));
    }

    if (max_val < threshold) {
        if (context.show_log) {
            output.log.emplace_back("maxVal < threshold " + std::to_string(threshold) + " , Quit.");
        }
        return false;
    }

    output.matched = true;
    output.max_similarity = max_val;
    output.center = BAASPoint{
        template_image.region.ul.x + cropped.cols / 2,
        template_image.region.ul.y + cropped.rows / 2
    };
    return true;
}

double FilterRGBMatchTemplateFeature::self_average_cost(const FeatureContext& context) const
{
    if (resource == nullptr) {
        return 0.0;
    }
    std::string image_key;
    if (!resource->resolve_key(context.image_resource_prefix, group_name, image_key)) {
        return 0.0;
    }

    BAASImage template_image;
    try {
        resource->get(image_key, template_image);
    } catch (const GetResourceError&) {
        return 0.0;
    }
    return static_cast<double>(template_image.image.rows) * static_cast<double>(template_image.image.cols);
}

void FilterRGBMatchTemplateFeature::show() const
{
    if (!kLog.should_log(BAASLogLevel::DEBUG)) {
        return;
    }
    _display_basic_info();
    BAAS_LOG_DEBUG(
            kLog,
            "feature.filter_rgb_match.show",
            "group_name",
            group_name,
            "check_mean_rgb",
            check_mean_rgb,
            "diff_r",
            static_cast<int>(mean_rgb_diff[0]),
            "diff_g",
            static_cast<int>(mean_rgb_diff[1]),
            "diff_b",
            static_cast<int>(mean_rgb_diff[2]),
            "threshold",
            threshold
    );
}

BAAS_NAMESPACE_END
