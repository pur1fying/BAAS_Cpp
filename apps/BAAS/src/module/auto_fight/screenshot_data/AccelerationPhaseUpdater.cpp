#include "module/auto_fight/screenshot_data/AccelerationPhaseUpdater.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>

#include "BAASExceptions.h"

BAAS_NAMESPACE_BEGIN

AccelerationPhaseUpdater::AccelerationPhaseUpdater(
        BAASLogger* logger,
        const FeatureContext& cost_ctx
)
    : BaseDataUpdater(logger),
      _time_cost(0.0)
{
    for (int i = 1; i <= 3; ++i) {
        const std::string feature_name = "fight_acc_phase" + std::to_string(i);
        if (!BAASFeature::contains(feature_name)) {
            if (this->logger) {
                this->logger->BAASError("AccelerationPhaseUpdater Required Feature [ " + feature_name + " ] not exist.");
            }
            throw ValueError("Required Feature [ " + feature_name + " ] not exist.");
        }
        const BaseFeature& feature = BAASFeature::get_feature(feature_name);
        acc_features.emplace_back(feature);
        _time_cost += feature.self_average_cost(cost_ctx);
    }
}

UpdaterResult AccelerationPhaseUpdater::update(const UpdaterRoundRequest& req)
{
    const FeatureContext ctx = req.make_feature_context();
    FeatureMatchResult match_output;
    for (std::size_t idx = 0; idx < acc_features.size(); ++idx) {
        if (acc_features[idx].get().appear(ctx, match_output)) {
            return AccPhaseUpdateResult{static_cast<std::uint8_t>(idx + 1)};
        }
    }
    return AccPhaseUpdateResult{std::nullopt};
}

double AccelerationPhaseUpdater::estimated_time_cost(const UpdaterScheduleFlags&) const
{
    return _time_cost;
}

std::string AccelerationPhaseUpdater::data_name() const
{
    return "Acc_State";
}

void AccelerationPhaseUpdater::display_data(const BattleSnapshot& snapshot) const
{
    if (!logger) {
        return;
    }
    if (!snapshot.acceleration_state.has_value()) {
        logger->BAASInfo("Acc_State : [  Unknown ]");
    } else {
        logger->BAASInfo("Acc_State : [    " +
                std::string(1, static_cast<char>('0' + snapshot.acceleration_state.value())) + "     ]");
    }
}

BAAS_NAMESPACE_END
