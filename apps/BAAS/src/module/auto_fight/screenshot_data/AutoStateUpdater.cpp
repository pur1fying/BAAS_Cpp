#include "module/auto_fight/screenshot_data/AutoStateUpdater.h"

#include <cstddef>
#include <optional>
#include <string>
#include <vector>

#include "BAASExceptions.h"

BAAS_NAMESPACE_BEGIN

AutoStateUpdater::AutoStateUpdater(
        BAASLogger* logger,
        const FeatureContext& cost_ctx
)
    : BaseDataUpdater(logger),
      _time_cost(0.0)
{
    const std::vector<std::string> feature_names = {
        "fight_auto_off",
        "fight_auto_on",
        "fight_auto_off2on_r_white",
        "fight_auto_off2on_l_white"
    };
    for (const auto& feature_name : feature_names) {
        if (!BAASFeature::contains(feature_name)) {
            if (this->logger) {
                this->logger->BAASError("AutoStateUpdater Required Feature [ " + feature_name + " ] not exist.");
            }
            throw ValueError("Required Feature [ " + feature_name + " ] not exist.");
        }
        const BaseFeature& feature = BAASFeature::get_feature(feature_name);
        auto_features.emplace_back(feature);
        _time_cost += feature.self_average_cost(cost_ctx);
    }
}

UpdaterResult AutoStateUpdater::update(const UpdaterRoundRequest& req)
{
    const FeatureContext ctx = req.make_feature_context();
    FeatureMatchResult match_output;
    for (std::size_t i = 0; i < auto_features.size(); ++i) {
        const BaseFeature& feature = auto_features[i].get();
        if (feature.appear(ctx, match_output)) {
            if (logger) {
                logger->BAASInfo(feature.get_name() + "  matched");
            }
            return AutoStateUpdateResult{i != 0};
        }
    }
    return AutoStateUpdateResult{std::nullopt};
}

double AutoStateUpdater::estimated_time_cost(const UpdaterScheduleFlags&) const
{
    return _time_cost;
}

std::string AutoStateUpdater::data_name() const
{
    return "Auto_State";
}

void AutoStateUpdater::display_data(const BattleSnapshot& snapshot) const
{
    if (!logger) {
        return;
    }
    if (!snapshot.auto_state.has_value()) {
        logger->BAASInfo("Auto      : [  UnKnown ]");
    } else if (snapshot.auto_state.value()) {
        logger->BAASInfo("Auto      : [    On    ]");
    } else {
        logger->BAASInfo("Auto      : [    OFF   ]");
    }
}

BAAS_NAMESPACE_END
