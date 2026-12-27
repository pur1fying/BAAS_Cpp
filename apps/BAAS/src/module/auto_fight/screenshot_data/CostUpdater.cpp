#include "module/auto_fight/screenshot_data/CostUpdater.h"

#include <algorithm>
#include <cassert>
#include <climits>
#include <cmath>
#include <format>
#include <map>
#include <string>
#include <vector>

#include "BAASExceptions.h"
#include "BAASImageResource.h"
#include "config/BAASStaticConfig.h"
#include "feature/BAASFeature.h"
#include "log/BAASModuleLogger.h"
#include "utils/BAASImageUtil.h"

BAAS_NAMESPACE_BEGIN

namespace {

const auto kLog = baas_get_logger("autofight.updater.cost");

} // namespace

const std::map<std::string, CostUpdater::battle_type_info> CostUpdater::battle_type_info_map = {
    {"normal", battle_type_info({10.0, 10.5, 11}, {824, 682, 1146, 698})},
    {"infinite_assault", battle_type_info({20.0, 20.5, 21.0, 21.5, 22}, {752, 687, 1149, 698})}
};

const int CostUpdater::negative_cost_check_block_count = 5;

CostUpdater::CostUpdater(
        const BAASUserConfig* user_config,
        const BattleCatalog& catalog
)
    : BaseDataUpdater(),
      battle_type(catalog.battle_type),
      image_resource_prefix(catalog.image_resource_prefix),
      positive_feature_name_("fight_" + catalog.battle_type + "_cost_positive"),
      negative_feature_name_("fight_" + catalog.battle_type + "_cost_negative")
{
    _init_static_value(user_config);
}

UpdaterResult CostUpdater::update(const UpdaterRoundRequest& req)
{
    if (req.frame.empty()) {
        return std::monostate{};
    }
    return CostUpdateResult{recognize_cost(req.frame.canonical_1280(), req.make_feature_context())};
}

double CostUpdater::recognize_cost(const cv::Mat& screenshot, const FeatureContext& feature_ctx) const
{
    if (screenshot.empty()) {
        return 0.0;
    }
    const int is_positive = cost_is_positive(feature_ctx);
    if (is_positive == 0) {
        return _detect_positive_cost(screenshot);
    }
    if (is_positive == 1) {
        return _detect_negative_cost(screenshot);
    }
    return 0.0;
}

double CostUpdater::estimated_time_cost(const UpdaterScheduleFlags&) const
{
    return average_cost;
}

std::string CostUpdater::data_name() const
{
    return "Cost";
}

std::string CostUpdater::cost_value_to_mask_name(double cost) const
{
    const std::string cost_key = std::format("{:.1f}", cost);
    if (resource != nullptr) {
        std::string resolved;
        (void)resource->resolve_key(image_resource_prefix, "plot_cost_mask", cost_key, resolved);
        return resolved;
    }
    return image_resource_prefix + "plot_cost_mask." + cost_key;
}

void CostUpdater::_init_static_value(const BAASUserConfig* user_config)
{
    if (static_config == nullptr) {
        throw RuntimeError("static_config is not initialized.");
    }
    detect_max_cost_when = user_config != nullptr
            ? user_config->getString("/auto_fight/detect_max_cost_when", "enter_fight")
            : "enter_fight";
    roi_y = static_config->getInt("/BAAS/auto_fight/cost/recognize_y/" + battle_type);

    if (detect_max_cost_when == "specify") {
        max_cost = user_config != nullptr
                ? user_config->getDouble("/auto_fight/max_cost", 10.0)
                : 10.0;
        _read_max_cost_mask();
        _prepare_current_cost_recognize();
    } else if (detect_max_cost_when == "enter_fight") {
        max_cost = 0.0;
    } else {
        BAAS_LOG_ERROR(kLog, "invalid_detect_max_cost_when", "value", detect_max_cost_when);
        throw ValueError("Invalid detect_max_cost_when value.");
    }

    average_cost = 100.0;
}

void CostUpdater::display_data(const BattleSnapshot& snapshot) const
{
    if (!kLog.should_log(BAASLogLevel::TRACE)) {
        return;
    }
    if (!snapshot.cost.has_value()) {
        BAAS_LOG_TRACE(kLog, "snapshot", "cost", "unknown");
    } else {
        BAAS_LOG_TRACE(kLog, "snapshot", "cost", snapshot.cost.value());
    }
}

void CostUpdater::detect_max_cost(const cv::Mat& screenshot, const FeatureContext& feature_ctx)
{
    BAAS_LOG_DEBUG(kLog, "detect_max_cost.start");
    if (screenshot.empty()) {
        throw ValueError("Cannot detect max cost from empty screenshot.");
    }
    const int is_positive = cost_is_positive(feature_ctx);
    if (is_positive == 2) {
        BAAS_LOG_ERROR(kLog, "detect_max_cost.sign_failed");
        throw RuntimeError("AutoFight Begin Failed to Detect Max Cost");
    }
    max_cost = detect_max_cost(screenshot, is_positive);
    BAAS_LOG_INFO(kLog, "detect_max_cost.detected",
            "positive", is_positive == 0,
            "max_cost", max_cost);
    _read_max_cost_mask();
    _prepare_current_cost_recognize();
}

void CostUpdater::_read_max_cost_mask()
{
    if (resource == nullptr) {
        throw RuntimeError("Image resource registry is not initialized.");
    }
    max_cost_mask_name = cost_value_to_mask_name(max_cost);
    BAAS_LOG_DEBUG(kLog, "read_max_cost_mask", "mask_name", max_cost_mask_name);
    if (!resource->is_loaded(max_cost_mask_name)) {
        BAAS_LOG_ERROR(kLog, "cost_mask_not_loaded", "mask_name", max_cost_mask_name);
        throw ValueError("Image Resource For Cost Mask Not Found.");
    }
    _read_max_cost_mask_map(max_cost);
}

void CostUpdater::_read_max_cost_mask_map(double cost)
{
    if (cost_mask_info_map.find(cost) != cost_mask_info_map.end()) {
        return;
    }
    if (resource == nullptr) {
        throw RuntimeError("Image resource registry is not initialized.");
    }
    const auto battle_it = battle_type_info_map.find(battle_type);
    if (battle_it == battle_type_info_map.end()) {
        throw ValueError("Unsupported battle_type for CostUpdater: " + battle_type);
    }

    const std::string template_name = cost_value_to_mask_name(cost);
    BAAS_LOG_DEBUG(kLog, "read_cost_mask_map", "image", template_name, "cost", cost);
    cv::Mat mask;
    resource->get(template_name, mask);
    const BAASRectangle roi = battle_it->second.roi;
    if (mask.empty() || roi.ul.x < 0 || roi.ul.y < 0 || roi.lr.x >= mask.cols || roi.lr.y >= mask.rows) {
        throw ValueError("Cost mask image is empty or smaller than expected ROI.");
    }
    cost_mask_info res;

    for (int y = roi.ul.y; y <= roi.lr.y; ++y) {
        cost_block block;
        int x = roi.ul.x;
        while (x <= roi.lr.x) {
            while (x <= roi.lr.x && !BAASImageUtil::judge_rgb_range(mask, {x, y}, {255, 255, 255}, {255, 255, 255})) {
                ++x;
            }
            if (x > roi.lr.x) {
                break;
            }

            const int start = x++;
            while (x <= roi.lr.x && BAASImageUtil::judge_rgb_range(mask, {x, y}, {255, 255, 255}, {255, 255, 255})) {
                ++x;
            }

            block.emplace_back(start, x - 1);
        }
        if (block.empty()) {
            continue;
        }
        if (res.block_count == 0) {
            res.block_count = static_cast<int>(block.size());
        } else if (res.block_count != static_cast<int>(block.size())) {
            BAAS_LOG_ERROR(kLog, "invalid_cost_mask",
                    "y", y,
                    "block_count", block.size(),
                    "expected", res.block_count);
            throw ValueError("Invalid Cost Mask");
        }
        if (res.start_y == 0) {
            res.start_y = y;
        }
        res.blocks.push_back(block);
    }

    if (res.block_count <= 0 || res.blocks.empty()) {
        throw ValueError("Invalid Cost Mask: no blocks found.");
    }

    res.rectangles.resize(static_cast<std::size_t>(res.block_count));
    const int y_end = res.start_y + static_cast<int>(res.blocks.size()) - 1;

    for (int i = 0; i < res.block_count; ++i) {
        int x_st = roi.ul.x;
        int x_end = roi.lr.x;
        for (const auto& block : res.blocks) {
            x_st = (std::max)(x_st, block[static_cast<std::size_t>(i)].first);
            x_end = (std::min)(x_end, block[static_cast<std::size_t>(i)].second);
        }
        res.rectangles[static_cast<std::size_t>(i)] = {x_st, res.start_y, x_end, y_end};
    }

    cost_mask_info_map[cost] = res;
}

void CostUpdater::display_cost_info_map() const
{
    if (!kLog.should_log(BAASLogLevel::DEBUG)) {
        return;
    }
    for (const auto& [cost, info] : cost_mask_info_map) {
        std::string rects;
        for (const auto& rect : info.rectangles) {
            rects += rect.to_string();
        }
        BAAS_LOG_DEBUG(kLog, "cost_info_map",
                "cost", cost,
                "block_count", info.block_count,
                "row_count", info.blocks.size(),
                "rectangles", rects);
    }
}

int CostUpdater::count_block_color(cv::Mat& image, bool draw_lines)
{
    (void)draw_lines;
    if (image.empty()) {
        return 0;
    }
    cv::Mat edges;
    cv::Canny(image, edges, 50, 150);
    std::vector<cv::Vec4i> lines;
    cv::HoughLinesP(edges, lines, 1, CV_PI / 180, 5, 5, 10);
    return static_cast<int>(lines.size());
}

double CostUpdater::detect_max_cost(const cv::Mat& image, int is_positive)
{
    if (image.empty()) {
        throw ValueError("Cannot detect max cost from empty image.");
    }
    const auto battle_it = battle_type_info_map.find(battle_type);
    if (battle_it == battle_type_info_map.end()) {
        throw ValueError("Unsupported battle_type for CostUpdater: " + battle_type);
    }
    double result = 0.0;
    int min_lines = INT_MAX;
    int check_block_count = (is_positive == 1) ? negative_cost_check_block_count : 0;

    const auto& possibles = battle_it->second.possible_cost;
    for (const auto& cost : possibles) {
        _read_max_cost_mask_map(cost);
        const auto& mask_info = cost_mask_info_map.at(cost);
        if (is_positive == 0) {
            check_block_count = mask_info.block_count;
        }
        const int bounded_blocks = (std::min)(
                check_block_count,
                static_cast<int>(mask_info.rectangles.size())
        );

        int cnt = 0;
        for (int i = 0; i < bounded_blocks; ++i) {
            cv::Mat img_roi = BAASImageUtil::crop(image, mask_info.rectangles[static_cast<std::size_t>(i)]);
            cnt += count_block_color(img_roi, false);
            if (cnt >= min_lines) {
                break;
            }
        }
        if (cnt < min_lines) {
            result = cost;
            min_lines = cnt;
        }
    }

    return result;
}

double CostUpdater::detect_max_cost(const cv::Mat& image, int is_positive, bool draw_rect)
{
    (void)draw_rect;
    return detect_max_cost(image, is_positive);
}

int CostUpdater::cost_is_positive(const FeatureContext& feature_ctx) const
{
    if (feature_ctx.frame.empty()) {
        return 2;
    }

    std::lock_guard<std::mutex> lock(feature_cache_mutex_);
    const std::uint64_t current_gen = BAASFeature::generation();
    const bool needs_init =
            !feature_cache_initialized_ ||
            cached_feature_generation_ != current_gen ||
            cached_image_prefix_ != feature_ctx.image_resource_prefix ||
            cached_rgb_key_ != feature_ctx.rgb_feature_key ||
            cached_screen_ratio_ != feature_ctx.screen_ratio ||
            cached_show_log_ != feature_ctx.show_log;
    if (needs_init) {
        feature_cache_.init(feature_ctx);
        cached_feature_generation_ = current_gen;
        cached_image_prefix_ = feature_ctx.image_resource_prefix;
        cached_rgb_key_ = feature_ctx.rgb_feature_key;
        cached_screen_ratio_ = feature_ctx.screen_ratio;
        cached_show_log_ = feature_ctx.show_log;
        feature_cache_initialized_ = true;
        feature_cache_init_count_.fetch_add(1, std::memory_order_release);
    } else {
        feature_cache_.set_frame_and_reset(feature_ctx.frame);
    }

    struct ScopedFrameRelease {
        FeatureCache& cache;

        ~ScopedFrameRelease() noexcept
        {
            try {
                cache.set_frame(ScreenshotFrame{});
            } catch (...) {
            }
        }
    };
    const ScopedFrameRelease release_guard{feature_cache_};

    if (feature_cache_.appear(positive_feature_name_)) {
        return 0;
    }
    if (feature_cache_.appear(negative_feature_name_)) {
        return 1;
    }
    return 2;
}

void CostUpdater::_prepare_current_cost_recognize()
{
    detect_info = cost_mask_info_map.at(max_cost);
    roi_y_idx = roi_y - detect_info.start_y;
    const double frac = max_cost - std::floor(max_cost);
    last_block_is_half = (frac > 0.4 && frac < 0.6);
    if (roi_y_idx < 0 || static_cast<std::size_t>(roi_y_idx) >= detect_info.blocks.size()) {
        throw ValueError("Cost recognize_y is outside loaded cost mask rows.");
    }
}

double CostUpdater::_detect_positive_cost(const cv::Mat& image) const
{
    if (image.empty() || roi_y < 0 || roi_y >= image.rows ||
        roi_y_idx < 0 || static_cast<std::size_t>(roi_y_idx) >= detect_info.blocks.size()) {
        return 0.0;
    }
    const auto& row_blocks = detect_info.blocks[static_cast<std::size_t>(roi_y_idx)];
    const int block_limit = (std::min)(detect_info.block_count, static_cast<int>(row_blocks.size()));
    if (block_limit <= 0) {
        return 0.0;
    }

    const cv::Vec3b c_c_min = {0, 0, 160};
    const cv::Vec3b c_c_max = {229, 255, 255};
    const cv::Vec3b c_e_min = {230, 170, 230};
    const cv::Vec3b c_e_max = {255, 255, 255};

    int last_cost_pixel_block = -1;
    int last_cost_pixel_x = -1;
    int last_end_pixel_block = -1;
    int last_end_pixel_x = -1;

    int fail_cnt = 0;
    const int tolerance = 3;
    bool need_check_interval = false;
    for (int i = 0; i < block_limit; ++i) {
        const auto& seg = row_blocks[static_cast<std::size_t>(i)];
        const int x_start = (std::max)(0, seg.first);
        const int x_end = (std::min)(image.cols - 1, seg.second);
        for (int j = x_start; j <= x_end; ++j) {
            if (BAASImageUtil::judge_rgb_range(image, {j, roi_y}, c_c_min, c_c_max)) {
                last_cost_pixel_block = i;
                last_cost_pixel_x = j;
                fail_cnt = 0;
                continue;
            }

            if (BAASImageUtil::judge_rgb_range(image, {j, roi_y}, c_e_min, c_e_max)) {
                last_end_pixel_block = i;
                last_end_pixel_x = j;
                fail_cnt = 0;
                continue;
            }

            if (last_end_pixel_block != -1) {
                return _calc_cost_from_block(last_end_pixel_x, last_end_pixel_block);
            }

            if (need_check_interval && i > 0) {
                const int gap_start = (std::max)(0, row_blocks[static_cast<std::size_t>(i - 1)].second + 1);
                const int gap_end = (std::min)(image.cols, seg.first);
                for (int k = gap_start; k < gap_end; ++k) {
                    if (BAASImageUtil::judge_rgb_range(image, {k, roi_y}, c_e_min, c_e_max)) {
                        return static_cast<double>(i);
                    }
                }
                need_check_interval = false;
            }

            if (++fail_cnt <= tolerance) {
                continue;
            }

            if (last_cost_pixel_block == -1) {
                return 0.0;
            }

            return _calc_cost_from_block(last_cost_pixel_x, last_cost_pixel_block);
        }
        need_check_interval = true;
    }

    return max_cost;
}

double CostUpdater::_detect_negative_cost(const cv::Mat& image) const
{
    if (image.empty() || roi_y < 0 || roi_y >= image.rows ||
        roi_y_idx < 0 || static_cast<std::size_t>(roi_y_idx) >= detect_info.blocks.size()) {
        return 0.0;
    }
    const auto& row_blocks = detect_info.blocks[static_cast<std::size_t>(roi_y_idx)];
    const int check_blocks = (std::min)(negative_cost_check_block_count, static_cast<int>(row_blocks.size()));
    if (check_blocks <= 0) {
        return 0.0;
    }

    const cv::Vec3b cost_pixel_min_rgb = {180, 100, 0};
    const cv::Vec3b cost_pixel_max_rgb = {255, 255, 120};

    for (int i = 0; i < check_blocks; ++i) {
        const auto& seg = row_blocks[static_cast<std::size_t>(i)];
        const int x_start = (std::max)(0, seg.first);
        const int x_end = (std::min)(image.cols - 1, seg.second);
        for (int j = x_start; j <= x_end; ++j) {
            if (!BAASImageUtil::judge_rgb_range(image, {j, roi_y}, cost_pixel_min_rgb, cost_pixel_max_rgb)) {
                return -1.0 * _calc_cost_from_block(j, i);
            }
        }
    }

    return -1.0 * static_cast<double>(check_blocks);
}

double CostUpdater::_calc_cost_from_block(int x, int block_idx) const
{
    if (roi_y_idx < 0 || static_cast<std::size_t>(roi_y_idx) >= detect_info.blocks.size()) {
        return 0.0;
    }
    const auto& row_blocks = detect_info.blocks[static_cast<std::size_t>(roi_y_idx)];
    if (block_idx < 0 || static_cast<std::size_t>(block_idx) >= row_blocks.size()) {
        return 0.0;
    }
    const auto& seg = row_blocks[static_cast<std::size_t>(block_idx)];
    const int width = seg.second - seg.first + 1;
    if (width <= 0) {
        return static_cast<double>(block_idx);
    }
    double decimal = static_cast<double>(x - seg.first) / static_cast<double>(width);
    if (block_idx == detect_info.block_count - 1 && last_block_is_half) {
        decimal *= 0.5;
    }
    return static_cast<double>(block_idx) + decimal;
}

BAAS_NAMESPACE_END
