#ifndef BAAS_CPP_MODULE_AUTO_FIGHT_SCREENSHOT_DATA_ACCELERATIONPHASEUPDATER_H_
#define BAAS_CPP_MODULE_AUTO_FIGHT_SCREENSHOT_DATA_ACCELERATIONPHASEUPDATER_H_

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "BaseDataUpdater.h"
#include "feature/BAASFeature.h"

BAAS_NAMESPACE_BEGIN

class AccelerationPhaseUpdater : public BaseDataUpdater {
public:
    explicit AccelerationPhaseUpdater(
            BAAS* baas,
            auto_fight_d* data
    );

    void update() override;

    double estimated_time_cost() override;

    constexpr std::string data_name() override;

    void display_data() override;

    void write_result_into_data() override;

private:
    double _time_cost = 0.0;
    std::vector<std::reference_wrapper<const BaseFeature>> acc_features;
    cv::Mat origin_screenshot;
    std::optional<std::uint8_t> result;
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_MODULE_AUTO_FIGHT_SCREENSHOT_DATA_ACCELERATIONPHASEUPDATER_H_
