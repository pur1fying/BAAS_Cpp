#include "module/auto_fight/screenshot_data/BattleTimeUpdater.h"

#include <cstddef>
#include <optional>
#include <string>
#include <vector>

#include "ocr/BAASOCR.h"
#include "utils/BAASImageUtil.h"
#include "utils/BAASStringUtil.h"

BAAS_NAMESPACE_BEGIN

const std::vector<std::string> BattleTimeUpdater::supported_time_formats = {
    "mm:ss.SSS",
    "mm:ss"
};

BattleTimeUpdater::BattleTimeUpdater(
        BAASLogger* logger,
        const RecognitionConfig& config
)
    : BaseDataUpdater(logger),
      time_format(config.time_format),
      ocr_region(config.region[0], config.region[1], config.region[2], config.region[3]),
      ocr_model_name(config.model)
{
    BAASOCR::shared().init({ocr_model_name});
}

UpdaterResult BattleTimeUpdater::update(const UpdaterRoundRequest& req)
{
    const cv::Mat cropped_image = req.frame.crop_native_from_1280(ocr_region);
    TextLine ocr_result;
    BAASOCR::shared().ocr_for_single_line(
            ocr_model_name,
            cropped_image,
            ocr_result,
            "",
            nullptr,
            "0123456789:."
    );

    switch (time_format) {
        case 0: {
            const auto p_1 = ocr_result.text.find(':');
            const auto p_2 = ocr_result.text.find('.', p_1);
            if (p_1 == std::string::npos || p_2 == std::string::npos) {
                return BattleTimeUpdateResult{std::nullopt};
            }
            const auto minute = ocr_result_to_int(ocr_result.text, 0, p_1);
            const auto second = ocr_result_to_int(ocr_result.text, p_1 + 1, p_2);
            const auto millisecond = ocr_result_to_int(ocr_result.text, p_2 + 1, ocr_result.text.size());
            if (!minute.has_value() || !second.has_value() || !millisecond.has_value()) {
                return BattleTimeUpdateResult{std::nullopt};
            }
            return BattleTimeUpdateResult{*minute * 60 * 1000 + *second * 1000 + *millisecond};
        }
        case 1: {
            const auto p = ocr_result.text.find(':');
            if (p == std::string::npos) {
                return BattleTimeUpdateResult{std::nullopt};
            }
            const auto minute = ocr_result_to_int(ocr_result.text, 0, p);
            const auto second = ocr_result_to_int(ocr_result.text, p + 1, ocr_result.text.size());
            if (!minute.has_value() || !second.has_value()) {
                return BattleTimeUpdateResult{std::nullopt};
            }
            return BattleTimeUpdateResult{*minute * 60 * 1000 + *second * 1000};
        }
    }

    return BattleTimeUpdateResult{std::nullopt};
}

std::optional<int> BattleTimeUpdater::ocr_result_to_int(
        const std::string& text,
        std::size_t start,
        std::size_t end
)
{
    int value = 0;
    for (std::size_t i = start; i < end; ++i) {
        if (text[i] >= '0' && text[i] <= '9') {
            value = value * 10 + (text[i] - '0');
        } else {
            return std::nullopt;
        }
    }
    return value;
}

double BattleTimeUpdater::estimated_time_cost(const UpdaterScheduleFlags&) const
{
    return 5e7;
}

void BattleTimeUpdater::display_data(const BattleSnapshot& snapshot) const
{
    if (!logger) {
        return;
    }
    if (!snapshot.fight_left_time_ms.has_value()) {
        logger->BAASInfo("BattleTime : No Value.");
    } else {
        logger->BAASInfo("BattleTime : [ " +
                BAASStringUtil::format_battle_time_ms(snapshot.fight_left_time_ms.value()) + " ]");
    }
}

std::string BattleTimeUpdater::data_name() const
{
    return "BattleTime";
}

BAAS_NAMESPACE_END
