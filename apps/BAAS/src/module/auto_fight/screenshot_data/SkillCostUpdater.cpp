#include "module/auto_fight/screenshot_data/SkillCostUpdater.h"

#include <algorithm>
#include <bit>
#include <charconv>
#include <cstddef>
#include <optional>
#include <string>
#include <vector>

#include "log/BAASModuleLogger.h"
#include "utils/BAASImageUtil.h"

BAAS_NAMESPACE_BEGIN

namespace {

const auto kLog = baas_get_logger("autofight.updater.skill_cost");

std::optional<int> parse_non_negative_int(const std::string& text) noexcept
{
    if (text.empty() || text.front() < '0' || text.front() > '9') {
        return std::nullopt;
    }
    int value = 0;
    const char* begin = text.data();
    const char* end = begin + text.size();
    const auto [ptr, ec] = std::from_chars(begin, end, value);
    if (ec != std::errc{} || ptr != end || value < 0) {
        return std::nullopt;
    }
    return value;
}

} // namespace

SkillCostUpdater::SkillCostUpdater(
        IOcrBackend& backend,
        const std::vector<OcrRegion>& regions,
        const std::string& model,
        float score_threshold
)
    : BaseDataUpdater(),
      backend_(backend),
      ocr_model_name(model),
      score_threshold_(score_threshold)
{
    for (const auto& region : regions) {
        skill_cost_ocr_region.emplace_back(region[0], region[1], region[2], region[3]);
    }
    backend_.init_languages({ocr_model_name});
}

void SkillCostUpdater::display_data(const BattleSnapshot& snapshot) const
{
    if (!kLog.should_log(BAASLogLevel::TRACE)) {
        return;
    }
    for (std::size_t i = 0; i < snapshot.skills.size(); ++i) {
        const auto& skill = snapshot.skills[i];
        if (!skill.cost.has_value()) {
            BAAS_LOG_TRACE(kLog, "snapshot.slot", "slot", i, "cost", "unknown");
        } else {
            BAAS_LOG_TRACE(kLog, "snapshot.slot", "slot", i, "cost", skill.cost.value());
        }
    }
}

std::string SkillCostUpdater::data_name() const
{
    return "SkillCost";
}

double SkillCostUpdater::estimated_time_cost(const UpdaterScheduleFlags& flags) const
{
    return static_cast<double>(std::popcount(flags.skill_cost_mask)) * 1e8;
}

UpdaterResult SkillCostUpdater::update(const UpdaterRoundRequest& req)
{
    SkillCostUpdateResult out;
    TextLine ocr_result;
    std::string filtered_text;

    const std::size_t slot_limit = (std::min)(skill_cost_ocr_region.size(), std::size_t{32});
    for (std::size_t i = 0; i < slot_limit; ++i) {
        if (!(req.skill_cost_mask & (1U << i))) {
            continue;
        }
        if (req.frame.empty()) {
            out.slot_costs.emplace_back(static_cast<int>(i), std::nullopt);
            continue;
        }

        const cv::Mat cropped_image = req.frame.crop_native_from_1280(skill_cost_ocr_region[i]);
        ocr_result = backend_.ocr_for_single_line(ocr_model_name, cropped_image, "0123456789");
        filtered_text.clear();

        for (std::size_t j = 0; j < ocr_result.text.size(); ++j) {
            if (j < ocr_result.charScores.size() && ocr_result.charScores[j] < score_threshold_) {
                continue;
            }
            filtered_text.push_back(ocr_result.text[j]);
        }

        out.slot_costs.emplace_back(static_cast<int>(i), parse_non_negative_int(filtered_text));
    }

    return out;
}

BAAS_NAMESPACE_END
