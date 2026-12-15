#ifndef BAAS_CPP_MODULE_AUTO_FIGHT_SCREENSHOT_DATA_SKILLCOSTUPDATER_H_
#define BAAS_CPP_MODULE_AUTO_FIGHT_SCREENSHOT_DATA_SKILLCOSTUPDATER_H_

#include <string>
#include <vector>

#include "BAASTypes.h"
#include "ocr_server/IOcrBackend.h"
#include "module/auto_fight/screenshot_data/BaseDataUpdater.h"
#include "module/auto_fight/workflow/WorkflowModel.h"

BAAS_NAMESPACE_BEGIN

class SkillCostUpdater : public BaseDataUpdater {
public:
    SkillCostUpdater(
            BAASLogger* logger,
            IOcrBackend& backend,
            const std::vector<OcrRegion>& regions,
            const std::string& model,
            float score_threshold = 0.3f
    );

    UpdaterResult update(const UpdaterRoundRequest& req) override;

    double estimated_time_cost(const UpdaterScheduleFlags& flags) const override;

    std::string data_name() const override;

    void display_data(const BattleSnapshot& snapshot) const override;

private:
    IOcrBackend& backend_;
    std::string ocr_model_name;
    float score_threshold_ = 0.3f;
    std::vector<BAASRectangle> skill_cost_ocr_region;
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_MODULE_AUTO_FIGHT_SCREENSHOT_DATA_SKILLCOSTUPDATER_H_
