#ifndef BAAS_CPP_MODULE_AUTO_FIGHT_SCREENSHOT_DATA_OBJECTPOSITIONUPDATER_H_
#define BAAS_CPP_MODULE_AUTO_FIGHT_SCREENSHOT_DATA_OBJECTPOSITIONUPDATER_H_

#include <memory>
#include <mutex>
#include <string>

#include "config/BAASUserConfig.h"
#include "module/auto_fight/screenshot_data/BaseDataUpdater.h"
#include "module/auto_fight/workflow/WorkflowResources.h"
#include "yolo/BAAS_yolo.h"

BAAS_NAMESPACE_BEGIN

class ObjectPositionUpdater : public BaseDataUpdater {
public:
    ObjectPositionUpdater(
            BAASLogger* logger,
            const BAASUserConfig* user_config,
            const YoloConfig& config,
            BattleCatalog& catalog,
            BattleSnapshot& initial_snapshot
    );

    UpdaterResult update(const UpdaterRoundRequest& req) override;

    double estimated_time_cost(const UpdaterScheduleFlags& flags) const override;

    std::string data_name() const override;

    void display_data(const BattleSnapshot& snapshot) const override;

private:
    void _init_time_cost();

    void _init_yolo_d(const BAASUserConfig* user_config, const YoloConfig& config);

    void _init_yolo_model(
            const ModelResource& model,
            BattleCatalog& catalog,
            BattleSnapshot& initial_snapshot
    );

    void _warm_up_session();

    const BattleCatalog& catalog_;
    yolo_d yolo_params_;
    mutable std::mutex run_mutex_;
    long long _yolo_last_update_t = 0;
    int _last_log_frames = 0;
    int _total_yolo_frames = 0;
    long long _last_show_frames_t = 0;
    long long _yolo_update_itv = 100;
    double average_cost = 1e9;
    NMS_option nms_op = NMS_option::GROUP_NMS;
    std::unique_ptr<BAAS_Yolo_v8> _yolo;

    static constexpr auto _display_format = "| {:>15}| {:>12}| {:>5}";
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_MODULE_AUTO_FIGHT_SCREENSHOT_DATA_OBJECTPOSITIONUPDATER_H_
