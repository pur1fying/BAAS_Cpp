#include "module/auto_fight/screenshot_data/BossHealthUpdater.h"

#include <optional>
#include <string>

#include "ocr/BAASOCR.h"
#include "utils/BAASImageUtil.h"

BAAS_NAMESPACE_BEGIN

BossHealthUpdater::BossHealthUpdater(
        BAASLogger* logger,
        const RecognitionConfig& config
)
    : BaseDataUpdater(logger),
      ocr_model_name(config.model),
      ocr_region(config.region[0], config.region[1], config.region[2], config.region[3]),
      current_ocr_region(config.current_region[0], config.current_region[1],
              config.current_region[2], config.current_region[3]),
      max_ocr_region(config.max_region[0], config.max_region[1],
              config.max_region[2], config.max_region[3])
{
    BAASOCR::shared().init({ocr_model_name});
}

UpdaterResult BossHealthUpdater::update(const UpdaterRoundRequest& req)
{
    BossHealthUpdateResult out;
    if (req.boss_health_flags & 0b100) {
        _update_all(req.screenshot, out);
        return out;
    }

    if (req.boss_health_flags & 0b010) {
        out.update_current = true;
        out.current_health = _update_current_health(req.screenshot);
    }

    if (req.boss_health_flags & 0b001) {
        out.update_max = true;
        out.max_health = _update_max_health(req.screenshot);
    }

    return out;
}

double BossHealthUpdater::estimated_time_cost(const UpdaterScheduleFlags&) const
{
    return 1e8;
}

void BossHealthUpdater::display_data(const BattleSnapshot& snapshot) const
{
    if (!logger) {
        return;
    }
    if (!snapshot.boss_current_health.has_value()) {
        logger->BAASInfo("Boss_C_Health : No Value.");
    } else {
        logger->BAASInfo("Boss_C_Health : [ " + std::to_string(snapshot.boss_current_health.value()) + " ]");
    }

    if (!snapshot.boss_max_health.has_value()) {
        logger->BAASInfo("Boss_M_Health : No Value.");
    } else {
        logger->BAASInfo("Boss_M_Health : [ " + std::to_string(snapshot.boss_max_health.value()) + " ]");
    }
}

std::string BossHealthUpdater::data_name() const
{
    return "BossHealth";
}

std::optional<long long> BossHealthUpdater::_update_current_health(const cv::Mat& screenshot) const
{
    cv::Mat cropped_image = BAASImageUtil::crop(screenshot, current_ocr_region);
    TextLine ocr_result;
    BAASOCR::shared().ocr_for_single_line(
            ocr_model_name,
            cropped_image,
            ocr_result,
            "c",
            logger,
            "0123456789"
    );
    return std::stoll(ocr_result.text);
}

std::optional<long long> BossHealthUpdater::_update_max_health(const cv::Mat& screenshot) const
{
    cv::Mat cropped_image = BAASImageUtil::crop(screenshot, max_ocr_region);
    TextLine ocr_result;
    BAASOCR::shared().ocr_for_single_line(
            ocr_model_name,
            cropped_image,
            ocr_result,
            "",
            nullptr,
            "0123456789"
    );
    return std::stoll(ocr_result.text);
}

void BossHealthUpdater::_update_all(const cv::Mat& screenshot, BossHealthUpdateResult& out) const
{
    out.update_current = true;
    out.update_max = true;
    cv::Mat cropped_image = BAASImageUtil::crop(screenshot, ocr_region);
    TextLine ocr_result;
    BAASOCR::shared().ocr_for_single_line(
            ocr_model_name,
            cropped_image,
            ocr_result,
            "",
            nullptr,
            "0123456789/"
    );
    const std::string& text = ocr_result.text;
    const auto p = text.find('/');
    if (p == std::string::npos) {
        out.current_health = std::nullopt;
        out.max_health = std::nullopt;
    } else {
        out.current_health = std::stoll(text.substr(0, p));
        out.max_health = std::stoll(text.substr(p + 1));
    }
}

BAAS_NAMESPACE_END
