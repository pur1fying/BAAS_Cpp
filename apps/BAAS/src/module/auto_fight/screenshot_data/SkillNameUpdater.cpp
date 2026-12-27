#include "module/auto_fight/screenshot_data/SkillNameUpdater.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <set>
#include <string>
#include <vector>

#include <opencv2/imgproc.hpp>

#include "config/BAASStaticConfig.h"
#include "log/BAASModuleLogger.h"
#include "utils/BAASImageUtil.h"

BAAS_NAMESPACE_BEGIN

namespace {

const auto kLog = baas_get_logger("autofight.updater.skill_name");

} // namespace

SkillNameUpdater::SkillNameUpdater(BattleCatalog& catalog)
    : BaseDataUpdater(),
      catalog_(catalog)
{
    const auto cfg = BAASStaticConfig::current_shared();
    if (!cfg) {
        throw RuntimeError("static_config is not initialized.");
    }
    each_skill_match_template_region = cfg->get<std::vector<BAASRectangle>>(
            "/BAAS/auto_fight/Skill/slot/match_template_regions"
    );
    if (static_cast<int>(each_skill_match_template_region.size()) != catalog.slot_count) {
        BAAS_LOG_ERROR(kLog, "slot_region_count_mismatch",
                "region_count", each_skill_match_template_region.size(),
                "slot_count", catalog.slot_count);
        return;
    }
    _threshold = cfg->getDouble("/BAAS/auto_fight/Skill/threshold");
    _rgb_diff = static_cast<std::uint8_t>(cfg->getUInt("/BAAS/auto_fight/Skill/rgb_diff"));
    _init_skill_estimated_match_template_cost(catalog);
}

UpdaterResult SkillNameUpdater::update(const UpdaterRoundRequest& req)
{
    SkillNameUpdateResult out;
    if (req.frame.empty()) {
        return out;
    }

    std::set<int> appeared_skill_idx;
    for (const auto& skill : req.prior_skills) {
        if (skill.index.has_value()) {
            appeared_skill_idx.insert(skill.index.value());
        }
    }

    const std::size_t slot_limit = (std::min)(
            req.each_slot_possible_templates.size(),
            each_skill_match_template_region.size());

    for (std::size_t i = 0; i < slot_limit; ++i) {
        if (i < req.prior_skills.size() && req.prior_skills[i].index.has_value()) {
            const auto& skill = req.prior_skills[i];
            if (skill.is_active.value_or(false)) {
                continue;
            }
            const int existing_idx = skill.index.value();
            if (existing_idx < 0 ||
                static_cast<std::size_t>(existing_idx) >= catalog_.all_possible_skills.size()) {
                continue;
            }
            const auto stop_it = req.stop_when_skill_is_activate.find(existing_idx);
            if (stop_it == req.stop_when_skill_is_activate.end() || !stop_it->second) {
                continue;
            }

            cv::Mat screenshot_crop_img = req.frame.crop_canonical_1280(each_skill_match_template_region[i]);
            for (const auto& active_template : catalog_.all_possible_skills[existing_idx].skill_active_templates) {
                if (_template_appear(screenshot_crop_img, active_template)) {
                    appeared_skill_idx.insert(existing_idx);
                    out.entries.push_back(SkillNameDetectedEntry{
                        static_cast<int>(i), existing_idx, true, true
                    });
                    break;
                }
            }
            continue;
        }

        cv::Mat screenshot_crop_img = req.frame.crop_canonical_1280(each_skill_match_template_region[i]);
        bool found = false;
        for (const int tmp_idx : req.each_slot_possible_templates[i]) {
            if (tmp_idx < 0 ||
                static_cast<std::size_t>(tmp_idx) >= catalog_.all_possible_skills.size() ||
                appeared_skill_idx.contains(tmp_idx)) {
                continue;
            }

            for (const auto& active_template : catalog_.all_possible_skills[tmp_idx].skill_active_templates) {
                if (_template_appear(screenshot_crop_img, active_template)) {
                    appeared_skill_idx.insert(tmp_idx);
                    out.entries.push_back(SkillNameDetectedEntry{
                        static_cast<int>(i), tmp_idx, true, false
                    });
                    found = true;
                    break;
                }
            }
            if (found) {
                break;
            }

            for (const auto& inactive_template : catalog_.all_possible_skills[tmp_idx].skill_inactive_templates) {
                if (_template_appear(screenshot_crop_img, inactive_template)) {
                    appeared_skill_idx.insert(tmp_idx);
                    out.entries.push_back(SkillNameDetectedEntry{
                        static_cast<int>(i), tmp_idx, false, false
                    });
                    found = true;
                    break;
                }
            }
            if (found) {
                break;
            }
        }
    }

    return out;
}

double SkillNameUpdater::estimated_time_cost(const UpdaterScheduleFlags& flags) const
{
    double cost = 0.0;
    for (std::size_t i = 0; i < flags.each_slot_possible_templates.size(); ++i) {
        std::size_t tmp_cnt = 0;
        for (const int skill_idx : flags.each_slot_possible_templates[i]) {
            if (skill_idx < 0 ||
                static_cast<std::size_t>(skill_idx) >= catalog_.all_possible_skills.size()) {
                continue;
            }
            tmp_cnt += catalog_.all_possible_skills[skill_idx].skill_active_templates.size() +
                       catalog_.all_possible_skills[skill_idx].skill_inactive_templates.size();
        }
        const double d_tmp_cnt = static_cast<double>(tmp_cnt);
        if (d_tmp_cnt <= 0.0) {
            continue;
        }
        for (std::size_t j = 0; j < flags.each_slot_possible_templates[i].size(); ++j) {
            const int skill_idx = flags.each_slot_possible_templates[i][j];
            if (skill_idx < 0 ||
                static_cast<std::size_t>(skill_idx) >= catalog_.all_possible_skills.size()) {
                continue;
            }
            const double weight = (std::max)(0.0, d_tmp_cnt - static_cast<double>(j)) / d_tmp_cnt;
            for (const auto& tmpl : catalog_.all_possible_skills[skill_idx].skill_active_templates) {
                if (i < tmpl.estimated_match_template_time_cost.size()) {
                    cost += tmpl.estimated_match_template_time_cost[i] * weight;
                }
            }
            for (const auto& tmpl : catalog_.all_possible_skills[skill_idx].skill_inactive_templates) {
                if (i < tmpl.estimated_match_template_time_cost.size()) {
                    cost += tmpl.estimated_match_template_time_cost[i] * weight;
                }
            }
        }
    }
    return cost;
}

std::string SkillNameUpdater::data_name() const
{
    return "SkillName";
}

void SkillNameUpdater::display_data(const BattleSnapshot& snapshot) const
{
    if (!kLog.should_log(BAASLogLevel::TRACE)) {
        return;
    }
    for (std::size_t i = 0; i < snapshot.skills.size(); ++i) {
        const auto& skill = snapshot.skills[i];
        if (!skill.index.has_value() ||
            skill.index.value() < 0 ||
            static_cast<std::size_t>(skill.index.value()) >= catalog_.all_possible_skills.size()) {
            BAAS_LOG_TRACE(kLog, "snapshot.slot", "slot", i, "skill", "unknown");
            continue;
        }
        BAAS_LOG_TRACE(kLog, "snapshot.slot",
                "slot", i,
                "skill", catalog_.all_possible_skills[skill.index.value()].name,
                "active", skill.is_active.value_or(false));
    }
}

void SkillNameUpdater::_init_skill_estimated_match_template_cost(BattleCatalog& catalog)
{
    if (catalog.slot_count <= 0 ||
        each_skill_match_template_region.size() < static_cast<std::size_t>(catalog.slot_count)) {
        return;
    }
    for (auto& skill : catalog.all_possible_skills) {
        for (auto& tmpl : skill.skill_active_templates) {
            tmpl.estimated_match_template_time_cost.resize(static_cast<std::size_t>(catalog.slot_count));
            for (int i = 0; i < catalog.slot_count; ++i) {
                tmpl.estimated_match_template_time_cost[i] = _calc_single_match_template_cost(
                        tmpl.template_image,
                        each_skill_match_template_region[i]
                );
            }
        }

        for (auto& tmpl : skill.skill_inactive_templates) {
            tmpl.estimated_match_template_time_cost.resize(static_cast<std::size_t>(catalog.slot_count));
            for (int i = 0; i < catalog.slot_count; ++i) {
                tmpl.estimated_match_template_time_cost[i] = _calc_single_match_template_cost(
                        tmpl.template_image,
                        each_skill_match_template_region[i]
                );
            }
        }
    }
}

bool SkillNameUpdater::_template_appear(const cv::Mat& screenshot_crop_img, const template_info& tmp) const
{
    if (screenshot_crop_img.empty() || tmp.template_image.empty() ||
        screenshot_crop_img.type() != tmp.template_image.type() ||
        tmp.template_image.cols > screenshot_crop_img.cols ||
        tmp.template_image.rows > screenshot_crop_img.rows) {
        return false;
    }

    cv::Mat match_result;
    cv::matchTemplate(
            screenshot_crop_img,
            tmp.template_image,
            match_result,
            cv::TM_CCOEFF_NORMED
    );

    double min_val = 0.0;
    double max_val = 0.0;
    cv::Point min_loc;
    cv::Point max_loc;
    cv::minMaxLoc(
            match_result,
            &min_val,
            &max_val,
            &min_loc,
            &max_loc
    );
    if (max_val < _threshold) {
        return false;
    }

    if (max_loc.x < 0 || max_loc.y < 0 ||
        max_loc.x + tmp.template_image.cols > screenshot_crop_img.cols ||
        max_loc.y + tmp.template_image.rows > screenshot_crop_img.rows) {
        return false;
    }
    const cv::Rect matched_region_roi(max_loc.x, max_loc.y, tmp.template_image.cols, tmp.template_image.rows);
    const cv::Vec3b matched_region_mean_rgb =
            BAASImageUtil::get_region_mean_rgb(screenshot_crop_img, matched_region_roi);
    if (std::abs(static_cast<int>(matched_region_mean_rgb[0]) - static_cast<int>(tmp.mean_rgb[0])) > _rgb_diff ||
        std::abs(static_cast<int>(matched_region_mean_rgb[1]) - static_cast<int>(tmp.mean_rgb[1])) > _rgb_diff ||
        std::abs(static_cast<int>(matched_region_mean_rgb[2]) - static_cast<int>(tmp.mean_rgb[2])) > _rgb_diff) {
        return false;
    }

    return true;
}

BAAS_NAMESPACE_END
