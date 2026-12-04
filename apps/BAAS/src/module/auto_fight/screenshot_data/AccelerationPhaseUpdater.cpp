#include "module/auto_fight/screenshot_data/AccelerationPhaseUpdater.h"

#include <cstddef>
#include <cstdint>
#include <string>

#include "BAAS.h"

BAAS_NAMESPACE_BEGIN

AccelerationPhaseUpdater::AccelerationPhaseUpdater(
        BAAS* baas,
        auto_fight_d* data
)
    : BaseDataUpdater(baas, data)
{
    _time_cost = 0.0;
    const FeatureContext cost_ctx = baas->make_feature_context(false);
    for (int i = 1; i <= 3; ++i) {
        const std::string feature_name = "fight_acc_phase" + std::to_string(i);
        if (!BAASFeature::contains(feature_name)) {
            logger->BAASError("AccelerationPhaseUpdater Required Feature [ " + feature_name + " ] not exist.");
            throw ValueError("Required Feature [ " + feature_name + " ] not exist.");
        }
        const BaseFeature& feature = BAASFeature::get_feature(feature_name);
        acc_features.emplace_back(feature);
        _time_cost += feature.self_average_cost(cost_ctx);
    }
}

void AccelerationPhaseUpdater::update()
{
    const FeatureContext ctx = baas->make_feature_context(false);
    FeatureMatchResult match_output;
    for (std::size_t idx = 0; idx < acc_features.size(); ++idx) {
        if (acc_features[idx].get().appear(ctx, match_output)) {
            result = static_cast<std::uint8_t>(idx + 1);
            return;
        }
    }
    result = std::nullopt;
}

double AccelerationPhaseUpdater::estimated_time_cost()
{
    return _time_cost;
}

constexpr std::string AccelerationPhaseUpdater::data_name()
{
    return "Acc_State";
}

void AccelerationPhaseUpdater::display_data()
{
    if (!data->acceleration_state.has_value()) {
        logger->BAASInfo("Acc_State : [  Unknown ]");
    } else {
        logger->BAASInfo("Acc_State : [    " + std::string(1, '0' + data->acceleration_state.value()) + "     ]");
    }
}

void AccelerationPhaseUpdater::write_result_into_data()
{
    data->acceleration_state = result;
}

BAAS_NAMESPACE_END
