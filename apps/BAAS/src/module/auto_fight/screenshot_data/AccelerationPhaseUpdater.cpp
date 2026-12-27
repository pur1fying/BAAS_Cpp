#include "module/auto_fight/screenshot_data/AccelerationPhaseUpdater.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>

#include "BAASExceptions.h"
#include "log/BAASModuleLogger.h"

BAAS_NAMESPACE_BEGIN

namespace {

const auto kLog = baas_get_logger("autofight.updater.acc_phase");

} // namespace

AccelerationPhaseUpdater::AccelerationPhaseUpdater(const FeatureContext& cost_ctx)
    : BaseDataUpdater(),
      _time_cost(0.0)
{
    for (int i = 1; i <= 3; ++i) {
        const std::string feature_name = "fight_acc_phase" + std::to_string(i);
        if (!BAASFeature::contains(feature_name)) {
            BAAS_LOG_ERROR(kLog, "required_feature_missing", "feature", feature_name);
            throw ValueError("Required Feature [ " + feature_name + " ] not exist.");
        }
        const BaseFeature& feature = BAASFeature::get_feature(feature_name);
        acc_features.emplace_back(feature);
        _time_cost += feature.self_average_cost(cost_ctx);
    }
}

UpdaterResult AccelerationPhaseUpdater::update(const UpdaterRoundRequest& req)
{
    if (req.frame.empty()) {
        return AccPhaseUpdateResult{std::nullopt};
    }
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
    if (!kLog.should_log(BAASLogLevel::TRACE)) {
        return;
    }
    if (!snapshot.acceleration_state.has_value()) {
        BAAS_LOG_TRACE(kLog, "snapshot", "acc_state", "unknown");
    } else {
        BAAS_LOG_TRACE(kLog, "snapshot", "acc_state", static_cast<int>(snapshot.acceleration_state.value()));
    }
}

BAAS_NAMESPACE_END
