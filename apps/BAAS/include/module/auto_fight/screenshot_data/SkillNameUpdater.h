#ifndef BAAS_CPP_MODULE_AUTO_FIGHT_SCREENSHOT_DATA_SKILLNAMEUPDATER_H_
#define BAAS_CPP_MODULE_AUTO_FIGHT_SCREENSHOT_DATA_SKILLNAMEUPDATER_H_

#include <cstdint>
#include <string>
#include <vector>

#include "BAASTypes.h"
#include "module/auto_fight/screenshot_data/BaseDataUpdater.h"

BAAS_NAMESPACE_BEGIN

class SkillNameUpdater : public BaseDataUpdater {
public:
    SkillNameUpdater(
            BAASLogger* logger,
            BattleCatalog& catalog
    );

    UpdaterResult update(const UpdaterRoundRequest& req) override;

    double estimated_time_cost(const UpdaterScheduleFlags& flags) const override;

    std::string data_name() const override;

    void display_data(const BattleSnapshot& snapshot) const override;

private:
    bool _template_appear(const cv::Mat& screenshot_crop_img, const template_info& tmp) const;

    void _init_skill_estimated_match_template_cost(BattleCatalog& catalog);

    inline static double _calc_single_match_template_cost(const cv::Mat& tmp, const BAASRectangle& region)
    {
        const int rows = region.height();
        const int cols = region.width();
        return static_cast<double>(tmp.cols * tmp.rows * (cols - tmp.cols + 1) * (rows - tmp.rows + 1));
    }

    const BattleCatalog& catalog_;
    double _threshold = 0.8;
    std::uint8_t _rgb_diff = 20;
    std::vector<BAASRectangle> each_skill_match_template_region;
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_MODULE_AUTO_FIGHT_SCREENSHOT_DATA_SKILLNAMEUPDATER_H_
