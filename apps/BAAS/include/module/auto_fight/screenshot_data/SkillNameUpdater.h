#ifndef BAAS_CPP_MODULE_AUTO_FIGHT_SCREENSHOT_DATA_SKILLNAMEUPDATER_H_
#define BAAS_CPP_MODULE_AUTO_FIGHT_SCREENSHOT_DATA_SKILLNAMEUPDATER_H_

#include <algorithm>
#include <array>
#include <cstdint>
#include <string>
#include <vector>

#include "BAASTypes.h"
#include "module/auto_fight/screenshot_data/BaseDataUpdater.h"

BAAS_NAMESPACE_BEGIN

class SkillNameUpdater : public BaseDataUpdater {
public:
    explicit SkillNameUpdater(BattleCatalog& catalog);

    UpdaterResult update(const UpdaterRoundRequest& req) override;

    double estimated_time_cost(const UpdaterScheduleFlags& flags) const override;

    std::string data_name() const override;

    void display_data(const BattleSnapshot& snapshot) const override;

private:
    struct PreparedGrayTemplate {
        int width = 0;
        int height = 0;
        std::vector<float> zero_mean_unit_norm;
    };

    struct PreparedBgrTemplate {
        int width = 0;
        int height = 0;
        double inv_norm = 0.0;
        std::vector<float> zero_mean_bgr;
    };

    struct PreparedSkillTemplate {
        int width = 0;
        int height = 0;
        int source_type = 0;
        cv::Vec3b mean_rgb{0, 0, 0};
        bool valid = false;
        bool has_quarter = false;
        bool has_half = false;
        bool has_full_gray = false;
        bool has_bgr = false;
        PreparedGrayTemplate full_gray;
        PreparedGrayTemplate half_gray;
        PreparedGrayTemplate quarter_gray;
        PreparedBgrTemplate full_bgr;
    };

    struct PreparedSkillEntry {
        std::vector<PreparedSkillTemplate> active_templates;
        std::vector<PreparedSkillTemplate> inactive_templates;
    };

    struct SlotPreparedContext;

    bool _template_appear(
            SlotPreparedContext& slot_ctx,
            const PreparedSkillTemplate& prepared,
            const template_info& raw_tmp
    ) const;

    void _init_skill_estimated_match_template_cost(BattleCatalog& catalog);

    void _init_prepared_templates(const BattleCatalog& catalog);

    inline static double _calc_single_match_template_cost(const cv::Mat& tmp, const BAASRectangle& region)
    {
        const int rows = region.height();
        const int cols = region.width();
        const int span_x = (std::max)(0, cols - tmp.cols + 1);
        const int span_y = (std::max)(0, rows - tmp.rows + 1);
        return static_cast<double>(tmp.cols) * static_cast<double>(tmp.rows) *
               static_cast<double>(span_x) * static_cast<double>(span_y);
    }

    const BattleCatalog& catalog_;
    double _threshold = 0.8;
    std::uint8_t _rgb_diff = 20;
    std::vector<BAASRectangle> each_skill_match_template_region;
    std::vector<PreparedSkillEntry> prepared_skills_;
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_MODULE_AUTO_FIGHT_SCREENSHOT_DATA_SKILLNAMEUPDATER_H_
