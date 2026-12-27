#include "feature/BaseFeature.h"

#include <algorithm>
#include <cstddef>
#include <unordered_map>

#include "BAASExceptions.h"
#include "feature/BAASFeature.h"
#include "log/BAASModuleLogger.h"

BAAS_NAMESPACE_BEGIN

namespace {

const auto kLog = baas_get_logger("feature");

} // namespace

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
    const auto snapshot = BAASFeature::snapshot();
    static const BAASFeature::FeatureMap kEmptyMap;
    std::unordered_map<const BaseFeature*, double> memo;
    return all_average_cost(context, snapshot ? *snapshot : kEmptyMap, memo);
}

double BaseFeature::all_average_cost(
        const FeatureContext& context,
        const std::map<std::string, std::shared_ptr<const BaseFeature>>& feature_map,
        std::unordered_map<const BaseFeature*, double>& memo
) const
{
    if (const auto cached = memo.find(this); cached != memo.end()) {
        return cached->second;
    }

    std::vector<double> all_costs;
    if (feature_type != -1) {
        all_costs.push_back(self_average_cost(context));
    }
    for (const auto& child_name : and_features) {
        if (const auto it = feature_map.find(child_name); it != feature_map.end() && it->second) {
            all_costs.push_back(it->second->all_average_cost(context, feature_map, memo));
        }
    }
    for (const auto& child_name : or_features) {
        if (const auto it = feature_map.find(child_name); it != feature_map.end() && it->second) {
            all_costs.push_back(it->second->all_average_cost(context, feature_map, memo));
        }
    }

    double result = 0.0;
    if (!all_costs.empty()) {
        std::sort(all_costs.begin(), all_costs.end());
        double sum = 0.0;
        for (std::size_t i = 0; i < all_costs.size(); ++i) {
            sum += all_costs[i] * static_cast<double>(all_costs.size() - i);
        }
        result = sum / static_cast<double>(all_costs.size());
    }
    memo[this] = result;
    return result;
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
    BAAS_LOG_DEBUG(
            kLog,
            "feature.basic_info",
            "name",
            name,
            "is_primitive",
            is_primitive(),
            "and_count",
            and_features.size(),
            "or_count",
            or_features.size()
    );
}

void BaseFeature::show() const
{
    BAAS_LOG_DEBUG(kLog, "feature.base.show", "name", name);
    _display_basic_info();
}

BAAS_NAMESPACE_END
