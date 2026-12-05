#include "feature/BaseFeature.h"

#include <algorithm>
#include <cstddef>

#include "BAASExceptions.h"
#include "BAASLogger.h"
#include "feature/BAASFeature.h"

BAAS_NAMESPACE_BEGIN

BaseFeature::BaseFeature(std::unique_ptr<BAASConfig> in_config)
    : config(std::move(in_config))
{
    feature_type = this->config->getInt("feature_type", -1);
    and_features = this->config->get<std::vector<std::string>>("and_features", {});
    or_features = this->config->get<std::vector<std::string>>("or_features", {});
}

bool BaseFeature::appear(
        const FeatureContext& context,
        FeatureMatchResult& output
) const
{
    (void)context;
    (void)output;
    throw RuntimeError("BaseFeature::appear should not be called directly.");
}

double BaseFeature::self_average_cost(const FeatureContext& context) const
{
    (void)context;
    throw RuntimeError("BaseFeature::self_average_cost should not be called directly.");
}

double BaseFeature::all_average_cost(const FeatureContext& context) const
{
    std::vector<double> all_costs;
    if (feature_type != -1) {
        all_costs.push_back(self_average_cost(context));
    }
    for (const auto& child_name : and_features) {
        all_costs.push_back(BAASFeature::get_feature(child_name).all_average_cost(context));
    }
    for (const auto& child_name : or_features) {
        all_costs.push_back(BAASFeature::get_feature(child_name).all_average_cost(context));
    }
    if (all_costs.empty()) {
        return 0.0;
    }
    std::sort(all_costs.begin(), all_costs.end());
    double sum = 0.0;
    for (std::size_t i = 0; i < all_costs.size(); ++i) {
        sum += all_costs[i] * static_cast<double>(all_costs.size() - i);
    }
    return sum / static_cast<double>(all_costs.size());
}

const std::vector<std::string>& BaseFeature::get_and_features() const
{
    return and_features;
}

const std::vector<std::string>& BaseFeature::get_or_features() const
{
    return or_features;
}

bool BaseFeature::is_primitive() const
{
    return and_features.empty() && or_features.empty();
}

bool BaseFeature::has_and_feature() const
{
    return !and_features.empty();
}

bool BaseFeature::has_or_feature() const
{
    return !or_features.empty();
}

void BaseFeature::_display_basic_info() const
{
    if (BAASGlobalLogger == nullptr) {
        return;
    }
    BAASGlobalLogger->BAASInfo("is_primitive        : [ " + std::to_string(is_primitive()) + " ]");
    BAASGlobalLogger->BAASInfo("and_feature_count   : [ " + std::to_string(and_features.size()) + " ]");
    BAASGlobalLogger->BAASInfo("or_feature_count    : [ " + std::to_string(or_features.size()) + " ]");
}

void BaseFeature::show() const
{
    if (BAASGlobalLogger == nullptr) {
        return;
    }
    BAASGlobalLogger->sub_title("BaseFeature");
    _display_basic_info();
}

BAAS_NAMESPACE_END
