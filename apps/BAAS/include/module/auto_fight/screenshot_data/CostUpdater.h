#ifndef BAAS_CPP_MODULE_AUTO_FIGHT_SCREENSHOT_DATA_COSTUPDATER_H_
#define BAAS_CPP_MODULE_AUTO_FIGHT_SCREENSHOT_DATA_COSTUPDATER_H_

#include <cstddef>
#include <filesystem>
#include <map>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "config/BAASUserConfig.h"
#include "feature/FeatureCache.h"
#include "module/auto_fight/screenshot_data/BaseDataUpdater.h"

BAAS_NAMESPACE_BEGIN

class CostUpdater : public BaseDataUpdater {
public:
    struct battle_type_info {
        std::vector<double> possible_cost;
        BAASRectangle roi;

        battle_type_info(const std::vector<double>& possible_cost, const BAASRectangle& roi)
            : possible_cost(possible_cost),
              roi(roi)
        {
        }
    };

    CostUpdater(
            const BAASUserConfig* user_config,
            const BattleCatalog& catalog
    );

    UpdaterResult update(const UpdaterRoundRequest& req) override;

    double estimated_time_cost(const UpdaterScheduleFlags& flags) const override;

    std::string data_name() const override;

    void display_data(const BattleSnapshot& snapshot) const override;

    void detect_max_cost(const cv::Mat& screenshot, const FeatureContext& feature_ctx);

    [[nodiscard]] double recognize_cost(const cv::Mat& screenshot, const FeatureContext& feature_ctx) const;

    inline const std::string& get_detect_max_cost_when() const noexcept
    {
        return detect_max_cost_when;
    }

    std::string cost_value_to_mask_name(double cost) const;

    void display_cost_info_map() const;

    double detect_max_cost(const cv::Mat& image, int is_positive, bool draw_rect);

    double detect_max_cost(const cv::Mat& image, int is_positive);

    [[nodiscard]] std::size_t feature_cache_init_count() const noexcept
    {
        std::lock_guard<std::mutex> lock(feature_cache_mutex_);
        return persistent_feature_cache_.init_count();
    }

private:
    using line = std::pair<int, int>;
    using cost_block = std::vector<line>;

    struct cost_mask_info {
        std::vector<cost_block> blocks;
        std::vector<BAASRectangle> rectangles;
        int start_y = 0;
        int block_count = 0;
    };

    double _calc_cost_from_block(int x, int block_idx) const;

    double _detect_positive_cost(const cv::Mat& image) const;

    double _detect_negative_cost(const cv::Mat& image) const;

    int cost_is_positive(const FeatureContext& feature_ctx) const;

    static int count_block_color(cv::Mat& image, bool draw_lines = false);

    void _read_max_cost_mask_map(double cost);

    void _prepare_current_cost_recognize();

    void _init_static_value(const BAASUserConfig* user_config);

    void _read_max_cost_mask();

    static const int negative_cost_check_block_count;
    static const std::map<std::string, battle_type_info> battle_type_info_map;

    std::string battle_type;
    std::string image_resource_prefix;
    std::string detect_max_cost_when;
    std::string max_cost_mask_name;
    std::string positive_feature_name_;
    std::string negative_feature_name_;
    std::map<double, cost_mask_info> cost_mask_info_map;

    mutable std::mutex feature_cache_mutex_;
    mutable PersistentFeatureCache persistent_feature_cache_;

    double max_cost = 0.0;
    bool last_block_is_half = false;
    double average_cost = 100.0;
    int roi_y = 0;
    cost_mask_info detect_info;
    int roi_y_idx = 0;
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_MODULE_AUTO_FIGHT_SCREENSHOT_DATA_COSTUPDATER_H_
