#include "module/auto_fight/screenshot_data/ObjectPositionUpdater.h"

#include <algorithm>
#include <cstddef>
#include <format>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "BAASGlobals.h"
#include "utils.h"
#include "utils/BAASChronoUtil.h"

BAAS_NAMESPACE_BEGIN

ObjectPositionUpdater::ObjectPositionUpdater(
        BAASLogger* logger,
        const BAASUserConfig* user_config,
        const YoloConfig& config,
        BattleCatalog& catalog,
        BattleSnapshot& initial_snapshot
)
    : BaseDataUpdater(logger),
      catalog_(catalog)
{
    if (this->logger) {
        this->logger->sub_title("AutoFight YOLO Init");
    }
    _init_yolo_d(user_config, config);
    _init_time_cost();
    _init_yolo_model(workflow_resources().models.at(config.model), catalog, initial_snapshot);
    _warm_up_session();
}

UpdaterResult ObjectPositionUpdater::update(const UpdaterRoundRequest& req)
{
    std::lock_guard<std::mutex> lock(run_mutex_);
    const long long now_ms = BAASChronoUtil::getCurrentTimeMS();

    if (now_ms - _last_show_frames_t > 1000) {
        if (_last_log_frames > 0 && logger) {
            logger->BAASInfo(std::format("[ YoloObj ] L_F : {} ({} ms)",
                    _last_log_frames, now_ms - _last_show_frames_t));
        }
        _last_log_frames = 0;
        _last_show_frames_t = now_ms;
    }

    if (now_ms - _yolo_last_update_t <= _yolo_update_itv) {
        return std::monostate{};
    }

    yolo_res y_result;
    cv::Mat frame = req.screenshot;
    _yolo->run_session(frame, y_result, nms_op);
    _yolo_last_update_t = now_ms;
    const auto t2 = BAASChronoUtil::getCurrentTimeMS();
    if (logger) {
        logger->BAASInfo(std::format("[ YoloObj ] Time Cost : {} ms", t2 - now_ms));
    }
    ++_total_yolo_frames;
    ++_last_log_frames;

    ObjectPositionUpdateResult out;
    out.raw_detections.reserve(y_result.results.size());
    for (const auto& r : y_result.results) {
        out.raw_detections.push_back(DetectedObjectPosition{
            r.class_id,
            r.confidence,
            DetectedObjectBox{r.box.x, r.box.y, r.box.width, r.box.height}
        });
    }

    for (const int target_cls : catalog_.all_possible_obj_idx) {
        std::optional<DetectedObjectPosition> best;
        for (const auto& det : out.raw_detections) {
            if (det.class_id == target_cls && (!best.has_value() || det.confidence > best->confidence)) {
                best = det;
            }
        }
        if (best.has_value()) {
            out.positions[target_cls] = *best;
        }
    }

    return out;
}

double ObjectPositionUpdater::estimated_time_cost(const UpdaterScheduleFlags&) const
{
    return average_cost;
}

std::string ObjectPositionUpdater::data_name() const
{
    return "ObjPos";
}

void ObjectPositionUpdater::display_data(const BattleSnapshot& snapshot) const
{
    if (!logger) {
        return;
    }
    if (snapshot.last_raw_yolo_detections.empty()) {
        logger->BAASInfo("Obj  : No Object Detected.");
        return;
    }

    logger->BAASInfo(std::format(_display_format, "Object Name", "Center", "Score"));
    const auto& classes = _yolo->get_classes();
    for (const auto& res : snapshot.last_raw_yolo_detections) {
        const std::string name = (res.class_id >= 0 && static_cast<std::size_t>(res.class_id) < classes.size())
                ? classes[res.class_id]
                : std::to_string(res.class_id);
        const int center_x = res.box.x + res.box.width / 2;
        const int center_y = res.box.y + res.box.height / 2;
        const std::string pos = std::format("({}, {})", center_x, center_y);
        const std::string conf = std::format("{:.2f}", res.confidence);
        logger->BAASInfo(std::format(_display_format, name, pos, conf));
    }
}

void ObjectPositionUpdater::_init_yolo_d(const BAASUserConfig* user_config, const YoloConfig& config)
{
    const auto& model = workflow_resources().models.at(config.model);
    yolo_params_.modelType = model.precision == "fp32"
            ? yolo_model_type::YOLO_DETECT_V8
            : yolo_model_type::YOLO_DETECT_V8_HALF;
    switch (config.nms_type) {
        case NmsType::GROUP:
            nms_op = NMS_option::GROUP_NMS;
            break;
        case NmsType::WHOLE:
            nms_op = NMS_option::WHOLE_NMS;
            break;
        case NmsType::NONE:
            nms_op = NMS_option::NO_NMS;
            break;
    }
    _yolo_update_itv = config.update_interval;
    yolo_params_.model_path = BAAS_YOLO_MODEL_DIR / config.model;
    yolo_params_.yaml_path = BAAS_YOLO_MODEL_DIR / model.yaml_path;
    if (user_config != nullptr) {
        auto* cfg = const_cast<BAASUserConfig*>(user_config);
        yolo_params_.iou_threshold = cfg->getFloat("/auto_fight/yolo/iou_threshold", 0.5f);
        yolo_params_.rect_threshold = cfg->getFloat("/auto_fight/yolo/rect_threshold", 0.6f);
        yolo_params_.gpu_id = cfg->getInt("/auto_fight/yolo/gpu_id", -1);
        yolo_params_.num_thread = cfg->getInt("/auto_fight/yolo/num_thread", 4);
        yolo_params_.enable_cpu_memory_arena = cfg->getBool("/auto_fight/yolo/enable_cpu_memory_arena", false);
    }
}

void ObjectPositionUpdater::_init_time_cost()
{
    if (yolo_params_.gpu_id >= 0) {
        average_cost = 2e8;
    } else {
        const double factor = (yolo_params_.num_thread * 0.5 > 2.0) ? 2.0 : (yolo_params_.num_thread * 0.5);
        average_cost = 2e9 / (factor > 0.0 ? factor : 0.5);
    }
}

void ObjectPositionUpdater::_init_yolo_model(
        const ModelResource& model,
        BattleCatalog& catalog,
        BattleSnapshot& initial_snapshot
)
{
    if (logger) {
        logger->BAASInfo("[ Model Init ]");
    }
    const auto s_t = BAASChronoUtil::getCurrentTimeMS();
    _yolo = std::make_unique<BAAS_Yolo_v8>();
    _yolo->init_model(yolo_params_, model.classes);
    const auto e_t = BAASChronoUtil::getCurrentTimeMS();
    if (logger) {
        logger->BAASInfo("Load Model T : " + std::to_string(e_t - s_t) + "ms");
    }

    const std::vector<std::string>& cls = _yolo->get_classes();
    if (logger) {
        logger->BAASInfo("Class Size   : " + std::to_string(cls.size()));
        logger->sub_title("List Formation Front Object");
    }

    catalog.all_possible_obj_idx.clear();
    catalog.obj_name_to_index_map.clear();
    initial_snapshot.obj_last_appeared_pos.clear();

    for (const auto& obj_name : catalog.all_possible_obj_names) {
        if (logger) {
            logger->BAASInfo(obj_name);
        }
        const auto it = std::find(cls.begin(), cls.end(), obj_name);
        const int idx_in_cls = static_cast<int>(std::distance(cls.begin(), it));
        catalog.all_possible_obj_idx.push_back(idx_in_cls);
        catalog.obj_name_to_index_map[obj_name] = idx_in_cls;
        initial_snapshot.obj_last_appeared_pos[idx_in_cls] = std::nullopt;
    }
}

void ObjectPositionUpdater::_warm_up_session()
{
    if (logger) {
        logger->BAASInfo("[ Session WarmUp ]");
    }
    const auto s_t = BAASChronoUtil::getCurrentTimeMS();
    _yolo->warm_up();
    const auto e_t = BAASChronoUtil::getCurrentTimeMS();
    if (logger) {
        logger->BAASInfo("WarmUp T    : " + std::to_string(e_t - s_t) + "ms");
    }
}

BAAS_NAMESPACE_END
