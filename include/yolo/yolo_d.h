#ifndef BAAS_CPP_YOLO_YOLO_D_H_
#define BAAS_CPP_YOLO_YOLO_D_H_

#include <filesystem>
#include <string>
#include <utility>
#include <vector>

#include <opencv2/core/types.hpp>

#include "core_defines.h"

BAAS_NAMESPACE_BEGIN

enum NMS_option {
    GROUP_NMS,
    WHOLE_NMS,
    NO_NMS,
};

enum yolo_model_type {
    YOLO_DETECT_V8,
    YOLO_DETECT_V8_HALF,
};

struct yolo_d {
    std::filesystem::path model_path;
    std::filesystem::path yaml_path;
    yolo_model_type modelType = YOLO_DETECT_V8;
    std::pair<int, int> img_size = {640, 640};
    float rect_threshold = 0.6f;
    float iou_threshold = 0.5f;

    int gpu_id = -1;
    int num_thread = 4;
    bool enable_cpu_memory_arena = false;
};

struct yolo_single_res {
    int class_id = -1;
    float confidence = 0.0f;
    cv::Rect box;
};

struct yolo_run_time_info {
    double pre_t = 0.0;
    double infer_t = 0.0;
    double post_t = 0.0;
};

struct yolo_res {
    std::vector<yolo_single_res> results;
    yolo_run_time_info time_info;
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_YOLO_YOLO_D_H_
