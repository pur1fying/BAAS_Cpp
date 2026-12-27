#include "module/auto_fight/screenshot_data/AutoStateUpdater.h"

#include <cstddef>
#include <optional>
#include <string>
#include <vector>

#include "BAASExceptions.h"
#include "log/BAASModuleLogger.h"

BAAS_NAMESPACE_BEGIN

namespace {

const auto kLog = baas_get_logger("autofight.updater.auto_state");

} // namespace

AutoStateUpdater::AutoStateUpdater(const FeatureContext& cost_ctx)
    : BaseDataUpdater(),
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
            BAAS_LOG_ERROR(kLog, "required_feature_missing", "feature", feature_name);
            throw ValueError("Required Feature [ " + feature_name + " ] not exist.");
        }
        const BaseFeature& feature = BAASFeature::get_feature(feature_name);
        auto_features.emplace_back(feature);
        _time_cost += feature.self_average_cost(cost_ctx);
    }
}

UpdaterResult AutoStateUpdater::update(const UpdaterRoundRequest& req)
{
    if (req.frame.empty()) {
        return AutoStateUpdateResult{std::nullopt};
    }
    const FeatureContext ctx = req.make_feature_context();
    FeatureMatchResult match_output;
    for (std::size_t i = 0; i < auto_features.size(); ++i) {
        const BaseFeature& feature = auto_features[i].get();
        if (feature.appear(ctx, match_output)) {
            BAAS_LOG_TRACE(kLog, "feature_matched", "feature", feature.get_name());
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
    if (!kLog.should_log(BAASLogLevel::TRACE)) {
        return;
    }
    if (!snapshot.auto_state.has_value()) {
        BAAS_LOG_TRACE(kLog, "snapshot", "auto_state", "unknown");
    } else {
        BAAS_LOG_TRACE(kLog, "snapshot", "auto_state", snapshot.auto_state.value());
    }
}

BAAS_NAMESPACE_END
