#ifndef BAAS_CPP_MODULE_AUTO_FIGHT_SCREENSHOT_DATA_BATTLETIMEUPDATER_H_
#define BAAS_CPP_MODULE_AUTO_FIGHT_SCREENSHOT_DATA_BATTLETIMEUPDATER_H_

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "BAASTypes.h"
#include "ocr_server/IOcrBackend.h"
#include "module/auto_fight/screenshot_data/BaseDataUpdater.h"
#include "module/auto_fight/workflow/WorkflowModel.h"

BAAS_NAMESPACE_BEGIN

class BattleTimeUpdater : public BaseDataUpdater {
public:
    BattleTimeUpdater(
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
    static std::optional<int> ocr_result_to_int(const std::string& text, std::size_t start, std::size_t end);

    static const std::vector<std::string> supported_time_formats;

    std::uint8_t time_format = 0;
    BAASRectangle ocr_region;
    std::string ocr_model_name;
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_MODULE_AUTO_FIGHT_SCREENSHOT_DATA_BATTLETIMEUPDATER_H_
