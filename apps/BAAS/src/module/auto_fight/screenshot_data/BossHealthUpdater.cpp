#include "module/auto_fight/screenshot_data/BossHealthUpdater.h"

#include <charconv>
#include <optional>
#include <string>

#include "log/BAASModuleLogger.h"
#include "utils/BAASImageUtil.h"

BAAS_NAMESPACE_BEGIN

namespace {

const auto kLog = baas_get_logger("autofight.updater.boss_health");

std::optional<long long> parse_non_negative_ll(const char* begin, const char* end) noexcept
{
    if (begin == nullptr || end == nullptr || begin >= end) {
        return std::nullopt;
    }
    if (*begin < '0' || *begin > '9') {
        return std::nullopt;
    }
    long long value = 0;
    const auto [ptr, ec] = std::from_chars(begin, end, value);
    if (ec != std::errc{} || ptr != end || value < 0) {
        return std::nullopt;
    }
    return value;
}

} // namespace

BossHealthUpdater::BossHealthUpdater(
        IOcrBackend& backend,
        const RecognitionConfig& config
)
    : BaseDataUpdater(),
      backend_(backend),
      ocr_model_name(config.model),
      ocr_region(config.region[0], config.region[1], config.region[2], config.region[3]),
      current_ocr_region(config.current_region[0], config.current_region[1],
              config.current_region[2], config.current_region[3]),
      max_ocr_region(config.max_region[0], config.max_region[1],
              config.max_region[2], config.max_region[3])
{
    backend_.init_languages({ocr_model_name});
}

UpdaterResult BossHealthUpdater::update(const UpdaterRoundRequest& req)
{
    BossHealthUpdateResult out;
    if (req.boss_health_flags & 0b100) {
        _update_all(req.frame, out);
        return out;
    }

    if (req.boss_health_flags & 0b010) {
        out.update_current = true;
        out.current_health = _update_current_health(req.frame);
    }

    if (req.boss_health_flags & 0b001) {
        out.update_max = true;
        out.max_health = _update_max_health(req.frame);
    }

    return out;
}

double BossHealthUpdater::estimated_time_cost(const UpdaterScheduleFlags&) const
{
    return 1e8;
}

void BossHealthUpdater::display_data(const BattleSnapshot& snapshot) const
{
    if (!kLog.should_log(BAASLogLevel::TRACE)) {
        return;
    }
    if (snapshot.boss_current_health.has_value()) {
        BAAS_LOG_TRACE(kLog, "snapshot.current_health", "value", snapshot.boss_current_health.value());
    } else {
        BAAS_LOG_TRACE(kLog, "snapshot.current_health", "value", "unknown");
    }
    if (snapshot.boss_max_health.has_value()) {
        BAAS_LOG_TRACE(kLog, "snapshot.max_health", "value", snapshot.boss_max_health.value());
    } else {
        BAAS_LOG_TRACE(kLog, "snapshot.max_health", "value", "unknown");
    }
}

std::string BossHealthUpdater::data_name() const
{
    return "BossHealth";
}

std::optional<long long> BossHealthUpdater::_update_current_health(const ScreenshotFrame& frame) const
{
    if (frame.empty()) {
        return std::nullopt;
    }
    const cv::Mat cropped_image = frame.crop_native_from_1280(current_ocr_region);
    const TextLine ocr_result = backend_.ocr_for_single_line(ocr_model_name, cropped_image, "0123456789");
    return parse_non_negative_ll(ocr_result.text.data(), ocr_result.text.data() + ocr_result.text.size());
}

std::optional<long long> BossHealthUpdater::_update_max_health(const ScreenshotFrame& frame) const
{
    if (frame.empty()) {
        return std::nullopt;
    }
    const cv::Mat cropped_image = frame.crop_native_from_1280(max_ocr_region);
    const TextLine ocr_result = backend_.ocr_for_single_line(ocr_model_name, cropped_image, "0123456789");
    return parse_non_negative_ll(ocr_result.text.data(), ocr_result.text.data() + ocr_result.text.size());
}

void BossHealthUpdater::_update_all(const ScreenshotFrame& frame, BossHealthUpdateResult& out) const
{
    out.update_current = true;
    out.update_max = true;
    if (frame.empty()) {
        out.current_health = std::nullopt;
        out.max_health = std::nullopt;
        return;
    }
    const cv::Mat cropped_image = frame.crop_native_from_1280(ocr_region);
    const TextLine ocr_result = backend_.ocr_for_single_line(ocr_model_name, cropped_image, "0123456789/");
    const std::string& text = ocr_result.text;
    const auto p = text.find('/');
    if (p == std::string::npos || text.find('/', p + 1) != std::string::npos) {
        out.current_health = std::nullopt;
        out.max_health = std::nullopt;
        return;
    }
    out.current_health = parse_non_negative_ll(text.data(), text.data() + p);
    out.max_health = parse_non_negative_ll(text.data() + p + 1, text.data() + text.size());
}

BAAS_NAMESPACE_END
