#include "module/auto_fight/screenshot_data/AutoStateUpdater.h"

#include <cstddef>
#include <string>
#include <vector>

#include "BAAS.h"

BAAS_NAMESPACE_BEGIN

AutoStateUpdater::AutoStateUpdater(
        BAAS* baas,
        auto_fight_d* data
)
    : BaseDataUpdater(baas, data)
{
    const std::vector<std::string> feature_names = {
        "fight_auto_off",
        "fight_auto_on",
        "fight_auto_off2on_r_white",
        "fight_auto_off2on_l_white"
    };
    _time_cost = 0.0;
    const FeatureContext cost_ctx = baas->make_feature_context(false);
    for (const auto& feature_name : feature_names) {
        if (!BAASFeature::contains(feature_name)) {
            logger->BAASError("AutoStateUpdater Required Feature [ " + feature_name + " ] not exist.");
            throw ValueError("Required Feature [ " + feature_name + " ] not exist.");
        }
        const BaseFeature& feature = BAASFeature::get_feature(feature_name);
        auto_features.emplace_back(feature);
        _time_cost += feature.self_average_cost(cost_ctx);
    }
}

void AutoStateUpdater::update()
{
    const FeatureContext ctx = baas->make_feature_context(false);
    FeatureMatchResult match_output;
    for (std::size_t i = 0; i < auto_features.size(); ++i) {
        const BaseFeature& feature = auto_features[i].get();
        if (feature.appear(ctx, match_output)) {
            logger->BAASInfo(feature.get_name() + "  matched");
            result = (i != 0);
            return;
        }
    }
    result = std::nullopt;
}

double AutoStateUpdater::estimated_time_cost()
{
    return _time_cost;
}

constexpr std::string AutoStateUpdater::data_name()
{
    return "Auto_State";
}

void AutoStateUpdater::display_data()
{
    if (!data->auto_state.has_value()) {
        logger->BAASInfo("Auto      : [  UnKnown ]");
    } else if (data->auto_state.value()) {
        logger->BAASInfo("Auto      : [    On    ]");
    } else {
        logger->BAASInfo("Auto      : [    OFF   ]");
    }
}

void AutoStateUpdater::write_result_into_data()
{
    data->auto_state = result;
}

BAAS_NAMESPACE_END
