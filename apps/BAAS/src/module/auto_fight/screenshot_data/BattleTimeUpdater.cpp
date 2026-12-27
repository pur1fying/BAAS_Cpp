#include "module/auto_fight/screenshot_data/BattleTimeUpdater.h"

#include <charconv>
#include <cstddef>
#include <limits>
#include <optional>
#include <string>
#include <vector>

#include "log/BAASModuleLogger.h"
#include "utils/BAASImageUtil.h"
#include "utils/BAASStringUtil.h"

BAAS_NAMESPACE_BEGIN

namespace {

const auto kLog = baas_get_logger("autofight.updater.battle_time");

std::optional<int> parse_fractional_ms(
        const std::string& text,
        std::size_t start,
        std::size_t end
) noexcept
{
    if (start >= end || end > text.size()) {
        return std::nullopt;
    }
    const std::size_t len = end - start;
    if (len > 3) {
        return std::nullopt;
    }
    int value = 0;
    for (std::size_t i = start; i < end; ++i) {
        const char ch = text[i];
        if (ch < '0' || ch > '9') {
            return std::nullopt;
        }
        value = value * 10 + (ch - '0');
    }
    if (len == 1) {
        value *= 100;
    } else if (len == 2) {
        value *= 10;
    }
    return value;
}

std::optional<int> combine_time_ms(int minute, int second, int millisecond) noexcept
{
    if (minute < 0 || second < 0 || second >= 60 || millisecond < 0 || millisecond >= 1000) {
        return std::nullopt;
    }
    const long long total = static_cast<long long>(minute) * 60LL * 1000LL +
            static_cast<long long>(second) * 1000LL +
            static_cast<long long>(millisecond);
    if (total < 0 || total > (std::numeric_limits<int>::max)()) {
        return std::nullopt;
    }
    return static_cast<int>(total);
}

} // namespace

const std::vector<std::string> BattleTimeUpdater::supported_time_formats = {
    "mm:ss.SSS",
    "mm:ss"
};

BattleTimeUpdater::BattleTimeUpdater(
        IOcrBackend& backend,
        const RecognitionConfig& config
)
    : BaseDataUpdater(),
      backend_(backend),
      time_format(config.time_format),
      ocr_region(config.region[0], config.region[1], config.region[2], config.region[3]),
      ocr_model_name(config.model)
{
    backend_.init_languages({ocr_model_name});
}

UpdaterResult BattleTimeUpdater::update(const UpdaterRoundRequest& req)
{
    if (req.frame.empty()) {
        return BattleTimeUpdateResult{std::nullopt};
    }
    const cv::Mat cropped_image = req.frame.crop_native_from_1280(ocr_region);
    const TextLine ocr_result = backend_.ocr_for_single_line(ocr_model_name, cropped_image, "0123456789:.");

    switch (time_format) {
        case 0: {
            const auto p_1 = ocr_result.text.find(':');
            if (p_1 == std::string::npos) {
                return BattleTimeUpdateResult{std::nullopt};
            }
            const auto p_2 = ocr_result.text.find('.', p_1 + 1);
            if (p_2 == std::string::npos) {
                return BattleTimeUpdateResult{std::nullopt};
            }
            const auto minute = ocr_result_to_int(ocr_result.text, 0, p_1);
            const auto second = ocr_result_to_int(ocr_result.text, p_1 + 1, p_2);
            const auto millisecond = parse_fractional_ms(ocr_result.text, p_2 + 1, ocr_result.text.size());
            if (!minute.has_value() || !second.has_value() || !millisecond.has_value()) {
                return BattleTimeUpdateResult{std::nullopt};
            }
            return BattleTimeUpdateResult{combine_time_ms(*minute, *second, *millisecond)};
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
            return BattleTimeUpdateResult{combine_time_ms(*minute, *second, 0)};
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
    if (start >= end || end > text.size()) {
        return std::nullopt;
    }
    const char* begin = text.data() + start;
    const char* finish = text.data() + end;
    if (*begin < '0' || *begin > '9') {
        return std::nullopt;
    }
    int value = 0;
    const auto [ptr, ec] = std::from_chars(begin, finish, value);
    if (ec != std::errc{} || ptr != finish || value < 0) {
        return std::nullopt;
    }
    return value;
}

double BattleTimeUpdater::estimated_time_cost(const UpdaterScheduleFlags&) const
{
    return 5e7;
}

void BattleTimeUpdater::display_data(const BattleSnapshot& snapshot) const
{
    if (!kLog.should_log(BAASLogLevel::TRACE)) {
        return;
    }
    if (!snapshot.fight_left_time_ms.has_value()) {
        BAAS_LOG_TRACE(kLog, "snapshot", "battle_time", "unknown");
    } else {
        BAAS_LOG_TRACE(kLog, "snapshot",
                "battle_time", BAASStringUtil::format_battle_time_ms(snapshot.fight_left_time_ms.value()),
                "left_time_ms", snapshot.fight_left_time_ms.value());
    }
}

std::string BattleTimeUpdater::data_name() const
{
    return "BattleTime";
}

BAAS_NAMESPACE_END
