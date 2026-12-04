#ifndef BAAS_CPP_MODULE_AUTO_FIGHT_SCREENSHOT_DATA_ACCELERATIONPHASEUPDATER_H_
#define BAAS_CPP_MODULE_AUTO_FIGHT_SCREENSHOT_DATA_ACCELERATIONPHASEUPDATER_H_

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "feature/BAASFeature.h"
#include "module/auto_fight/screenshot_data/BaseDataUpdater.h"

BAAS_NAMESPACE_BEGIN

class AccelerationPhaseUpdater : public BaseDataUpdater {
public:
    AccelerationPhaseUpdater(
            BAASLogger* logger,
            const FeatureContext& cost_ctx
    );

    UpdaterResult update(const UpdaterRoundRequest& req) override;

    double estimated_time_cost(const UpdaterScheduleFlags& flags) const override;

    std::string data_name() const override;

    void display_data(const BattleSnapshot& snapshot) const override;

private:
    double _time_cost = 0.0;
    std::vector<std::reference_wrapper<const BaseFeature>> acc_features;
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_MODULE_AUTO_FIGHT_SCREENSHOT_DATA_ACCELERATIONPHASEUPDATER_H_
