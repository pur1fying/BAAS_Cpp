#ifndef BAAS_CPP_MODULE_AUTO_FIGHT_SCREENSHOT_DATA_BOSSHEALTHUPDATER_H_
#define BAAS_CPP_MODULE_AUTO_FIGHT_SCREENSHOT_DATA_BOSSHEALTHUPDATER_H_

#include <optional>
#include <string>

#include "BAASTypes.h"
#include "ocr_server/IOcrBackend.h"
#include "module/auto_fight/screenshot_data/BaseDataUpdater.h"
#include "module/auto_fight/workflow/WorkflowModel.h"

BAAS_NAMESPACE_BEGIN

class BossHealthUpdater : public BaseDataUpdater {
public:
    BossHealthUpdater(
            BAASLogger* logger,
            IOcrBackend& backend,
            const RecognitionConfig& config
    );

    UpdaterResult update(const UpdaterRoundRequest& req) override;

    double estimated_time_cost(const UpdaterScheduleFlags& flags) const override;

    std::string data_name() const override;

    void display_data(const BattleSnapshot& snapshot) const override;

private:
    IOcrBackend& backend_;
    void _update_all(const ScreenshotFrame& frame, BossHealthUpdateResult& out) const;

    std::optional<long long> _update_current_health(const ScreenshotFrame& frame) const;

    std::optional<long long> _update_max_health(const ScreenshotFrame& frame) const;

    std::string ocr_model_name;
    BAASRectangle ocr_region;
    BAASRectangle current_ocr_region;
    BAASRectangle max_ocr_region;
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_MODULE_AUTO_FIGHT_SCREENSHOT_DATA_BOSSHEALTHUPDATER_H_
