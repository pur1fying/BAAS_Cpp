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
#include "utils/BAASImageUtil.h"

BAAS_NAMESPACE_BEGIN

const std::map<std::string, CostUpdater::battle_type_info> CostUpdater::battle_type_info_map = {
    {"normal", battle_type_info({10.0, 10.5, 11}, {824, 682, 1146, 698})},
    {"infinite_assault", battle_type_info({20.0, 20.5, 21.0, 21.5, 22}, {752, 687, 1149, 698})}
};

const int CostUpdater::negative_cost_check_block_count = 5;

CostUpdater::CostUpdater(
        BAASLogger* logger,
        const BAASUserConfig* user_config,
        const BattleCatalog& catalog
)
    : BaseDataUpdater(logger),
      battle_type(catalog.battle_type),
      image_resource_prefix(catalog.image_resource_prefix)
{
    _init_static_value(user_config);
}

UpdaterResult CostUpdater::update(const UpdaterRoundRequest& req)
{
    return CostUpdateResult{recognize_cost(req.frame.canonical_1280(), req.make_feature_context())};
}

double CostUpdater::recognize_cost(const cv::Mat& screenshot, const FeatureContext& feature_ctx) const
{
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
    detect_max_cost_when = user_config != nullptr
            ? const_cast<BAASUserConfig*>(user_config)->getString("/auto_fight/detect_max_cost_when", "enter_fight")
            : "enter_fight";
    roi_y = static_config->getInt("/BAAS/auto_fight/cost/recognize_y/" + battle_type);

    if (detect_max_cost_when == "specify") {
        max_cost = user_config != nullptr
                ? const_cast<BAASUserConfig*>(user_config)->getDouble("/auto_fight/max_cost", 10.0)
                : 10.0;
        _read_max_cost_mask();
        _prepare_current_cost_recognize();
    } else if (detect_max_cost_when == "enter_fight") {
        max_cost = 0.0;
    } else {
        if (logger) {
            logger->BAASError("Invalid detect_max_cost_when value [ " + detect_max_cost_when + " ].");
        }
        throw ValueError("Invalid detect_max_cost_when value.");
    }

    average_cost = 100.0;
}

void CostUpdater::display_data(const BattleSnapshot& snapshot) const
{
    if (!logger) {
        return;
    }
    if (!snapshot.cost.has_value()) {
        logger->BAASInfo("Cost : No Value.");
    } else {
        logger->BAASInfo("Cost : [ " + std::to_string(snapshot.cost.value()) + " ]");
    }
}

void CostUpdater::detect_max_cost(const cv::Mat& screenshot, const FeatureContext& feature_ctx)
{
    if (logger) {
        logger->sub_title("Detect Max Cost");
    }
    const int is_positive = cost_is_positive(feature_ctx);
    if (is_positive == 2) {
        if (logger) {
            logger->BAASError("Failed to detect cost is positive or negative");
        }
        throw RuntimeError("AutoFight Begin Failed to Detect Max Cost");
    }
    if (logger) {
        logger->BAASInfo("Cost is positive --> " + std::to_string(is_positive == 0));
    }
    max_cost = detect_max_cost(screenshot, is_positive);
    if (logger) {
        logger->BAASInfo("Detected Max Cost : " + std::to_string(max_cost));
    }
    _read_max_cost_mask();
    _prepare_current_cost_recognize();
}

void CostUpdater::_read_max_cost_mask()
{
    if (logger) {
        logger->sub_title("Cost Detection Mask");
    }
    max_cost_mask_name = cost_value_to_mask_name(max_cost);
    if (logger) {
        logger->BAASInfo("Mask Image Name : " + max_cost_mask_name);
    }
    if (!resource->is_loaded(max_cost_mask_name)) {
        if (logger) {
            logger->BAASInfo("Cost Mask [ " + max_cost_mask_name + " ] not loaded.");
        }
        throw ValueError("Image Resource For Cost Mask Not Found.");
    }
    _read_max_cost_mask_map(max_cost);
}

void CostUpdater::_read_max_cost_mask_map(double cost)
{
    if (cost_mask_info_map.find(cost) != cost_mask_info_map.end()) {
        return;
    }

    const std::string template_name = cost_value_to_mask_name(cost);
    if (logger) {
        logger->sub_title("Read Cost Mask");
        logger->BAASInfo("Image : " + template_name);
    }
    cv::Mat mask;
    resource->get(template_name, mask);
    const BAASRectangle roi = battle_type_info_map.at(battle_type).roi;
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
            if (logger) {
                logger->BAASInfo("Invalid Cost Mask, block count at y = " + std::to_string(y) +
                        " is " + std::to_string(block.size()) + " , expected " + std::to_string(res.block_count));
            }
            throw ValueError("Invalid Cost Mask");
        }
        if (res.start_y == 0) {
            res.start_y = y;
        }
        res.blocks.push_back(block);
    }

    res.rectangles.resize(res.block_count);
    const int y_end = res.start_y + static_cast<int>(res.blocks.size()) - 1;

    for (int i = 0; i < res.block_count; ++i) {
        int x_st = roi.ul.x;
        int x_end = roi.lr.x;
        for (const auto& block : res.blocks) {
            x_st = std::max(x_st, block[i].first);
            x_end = std::min(x_end, block[i].second);
        }
        res.rectangles[i] = {x_st, res.start_y, x_end, y_end};
    }

    cost_mask_info_map[cost] = res;
}

void CostUpdater::display_cost_info_map() const
{
    if (!logger) {
        return;
    }
    logger->sub_title("Display Cost Info Map");
    for (const auto& [cost, info] : cost_mask_info_map) {
        logger->BAASInfo("Cost : " + std::to_string(cost));
        logger->BAASInfo("Block Count:" + std::to_string(info.block_count));
        logger->BAASInfo("Blocks : ");
        for (const auto& block : info.blocks) {
            if (block.empty()) {
                continue;
            }
            std::string tmp;
            for (const auto& [start, end] : block) {
                tmp += std::format("({:4d} {:4d})", start, end) + " ";
            }
            logger->BAASInfo(tmp);
        }
        logger->BAASInfo("Rectangles : ");
        std::string tmp;
        for (const auto& rect : info.rectangles) {
            tmp += rect.to_string();
        }
        logger->BAASInfo(tmp);
    }
}

int CostUpdater::count_block_color(cv::Mat& image, bool draw_lines)
{
    cv::Mat edges;
    cv::Canny(image, edges, 50, 150);
    std::vector<cv::Vec4i> lines;
    cv::HoughLinesP(edges, lines, 1, CV_PI / 180, 5, 5, 10);
    if (draw_lines) {
        for (const auto& l : lines) {
            cv::line(image, cv::Point(l[0], l[1]), cv::Point(l[2], l[3]),
                    cv::Scalar(0, 0, 255), 1, cv::LINE_AA);
        }
    }
    return static_cast<int>(lines.size());
}

double CostUpdater::detect_max_cost(const cv::Mat& image, int is_positive)
{
    double result = 0.0;
    int min_lines = INT_MAX;
    int check_block_count = (is_positive == 1) ? negative_cost_check_block_count : 0;

    const auto& possibles = battle_type_info_map.at(battle_type).possible_cost;
    for (const auto& cost : possibles) {
        _read_max_cost_mask_map(cost);
        const auto& mask_info = cost_mask_info_map.at(cost);
        if (is_positive == 0) {
            check_block_count = mask_info.block_count;
        }

        int cnt = 0;
        for (int i = 0; i < check_block_count; ++i) {
            cv::Mat img_roi = BAASImageUtil::crop(image, mask_info.rectangles[i]);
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
    if (!draw_rect) {
        return detect_max_cost(image, is_positive);
    }
    double result = 0.0;
    int min_lines = INT_MAX;
    const auto& possibles = battle_type_info_map.at(battle_type).possible_cost;
    int check_block_count = (is_positive == 1) ? negative_cost_check_block_count : 0;

    for (const auto& cost : possibles) {
        _read_max_cost_mask_map(cost);
        const auto& mask_info = cost_mask_info_map.at(cost);
        if (is_positive == 0) {
            check_block_count = mask_info.block_count;
        }

        int cnt = 0;
        cv::Mat draw_img = cv::Mat(720, 1280, CV_8UC3, cv::Scalar(0, 0, 0));
        for (int i = 0; i < check_block_count; ++i) {
            cv::Mat img_roi = BAASImageUtil::crop(image, mask_info.rectangles[i]).clone();
            cnt += count_block_color(img_roi, true);
            const cv::Rect roi(
                    cv::Point(mask_info.rectangles[i].ul.x, mask_info.rectangles[i].ul.y),
                    cv::Point(mask_info.rectangles[i].lr.x, mask_info.rectangles[i].lr.y));
            img_roi.copyTo(draw_img(roi));
        }
        if (cnt < min_lines) {
            result = cost;
            min_lines = cnt;
        }
    }

    return result;
}

int CostUpdater::cost_is_positive(const FeatureContext& feature_ctx) const
{
    FeatureCache local_cache(feature_ctx);
    if (local_cache.appear("fight_" + battle_type + "_cost_positive")) {
        return 0;
    }
    if (local_cache.appear("fight_" + battle_type + "_cost_negative")) {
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
    assert(roi_y_idx >= 0);
}

double CostUpdater::_detect_positive_cost(const cv::Mat& image) const
{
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
    for (int i = 0; i <= detect_info.block_count - 1; ++i) {
        for (int j = detect_info.blocks[roi_y_idx][i].first; j <= detect_info.blocks[roi_y_idx][i].second; ++j) {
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

            if (need_check_interval) {
                for (int k = detect_info.blocks[roi_y_idx][i - 1].second + 1;
                     k < detect_info.blocks[roi_y_idx][i].first; ++k) {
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
    const cv::Vec3b cost_pixel_min_rgb = {180, 100, 0};
    const cv::Vec3b cost_pixel_max_rgb = {255, 255, 120};

    for (int i = 0; i < negative_cost_check_block_count; ++i) {
        for (int j = detect_info.blocks[roi_y_idx][i].first; j <= detect_info.blocks[roi_y_idx][i].second; ++j) {
            if (!BAASImageUtil::judge_rgb_range(image, {j, roi_y}, cost_pixel_min_rgb, cost_pixel_max_rgb)) {
                return -1.0 * _calc_cost_from_block(j, i);
            }
        }
    }

    return -1.0 * static_cast<double>(negative_cost_check_block_count);
}

double CostUpdater::_calc_cost_from_block(int x, int block_idx) const
{
    double decimal = static_cast<double>(x - detect_info.blocks[roi_y_idx][block_idx].first) /
            static_cast<double>(detect_info.blocks[roi_y_idx][block_idx].second -
                                detect_info.blocks[roi_y_idx][block_idx].first + 1);
    if (block_idx == detect_info.block_count - 1 && last_block_is_half) {
        decimal *= 0.5;
    }
    return static_cast<double>(block_idx) + decimal;
}

BAAS_NAMESPACE_END
