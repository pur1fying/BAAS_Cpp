#ifndef BAAS_CPP_YOLO_BAAS_YOLO_H_
#define BAAS_CPP_YOLO_BAAS_YOLO_H_

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <utility>
#include <vector>

#include <onnxruntime/onnxruntime_cxx_api.h>

#include "inference/OrtSessionRunner.h"
#include "yolo/yolo_d.h"

BAAS_NAMESPACE_BEGIN

class BAAS_Yolo_v8 {
public:
    BAAS_Yolo_v8() = default;
    ~BAAS_Yolo_v8() = default;

    BAAS_Yolo_v8(const BAAS_Yolo_v8&) = delete;
    BAAS_Yolo_v8& operator=(const BAAS_Yolo_v8&) = delete;

    void preprocess_input_image(
            const cv::Mat& In,
            cv::Mat& Out
    );

    void init_model(const yolo_d& d);

    void init_model(
            const yolo_d& d,
            const std::vector<std::string>& model_classes
    );

    void run_session(
            const cv::Mat& In,
            yolo_res& Out,
            NMS_option nms_op = NO_NMS
    );

    void warm_up();

    [[nodiscard]] const std::vector<std::string>& get_classes() const noexcept
    {
        return classes;
    }

private:
    void _init_yaml();

    void _get_group_num_Out(
            int strideNum,
            int signalResultNum,
            const float* data,
            yolo_res& Out
    ) const;

    void _get_whole_nms_Out(
            int strideNum,
            int signalResultNum,
            const float* data,
            yolo_res& Out
    ) const;

    void _get_no_nms_Out(
            int strideNum,
            int signalResultNum,
            const float* data,
            yolo_res& Out
    ) const;

    template <typename Scalar>
    void _tensor_process(
            std::vector<Scalar>& blob,
            yolo_res& Out,
            NMS_option nms_op
    );

    std::vector<std::string> classes;
    std::filesystem::path model_path;
    std::filesystem::path yaml_path;
    yolo_model_type type = YOLO_DETECT_V8;

    OrtSessionRunner runner_;
    Ort::MemoryInfo memory_info_ = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeCPU);

    std::vector<float> fp32_blob_;
    std::vector<Ort::Float16_t> fp16_blob_;

    int num_thread = 4;
    int gpu_id = -1;

    std::pair<int, int> img_size = {640, 640};
    std::vector<std::int64_t> inputNodeDims = {1, 3, 640, 640};
    std::size_t tensor_size = 0;
    float rect_confidence_threshold = 0.6f;
    float iou_threshold = 0.5f;
    float resize_scales = 1.0f;
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_YOLO_BAAS_YOLO_H_
