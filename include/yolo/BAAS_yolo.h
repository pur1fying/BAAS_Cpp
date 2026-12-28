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

void fill_yolo_blob(const cv::Mat& rgb, std::vector<float>& blob);

void fill_yolo_blob(const cv::Mat& rgb, std::vector<Ort::Float16_t>& blob);

// Packs an already-resized 8-bit BGR/gray image into a top-left aligned, zero-padded RGB CHW blob
// (the fused run_session path; equals preprocess_input_image_with_scale + fill_yolo_blob).
void fill_yolo_letterbox_blob(
        const cv::Mat& resized,
        int target_height,
        int target_width,
        std::vector<float>& blob
);

void fill_yolo_letterbox_blob(
        const cv::Mat& resized,
        int target_height,
        int target_width,
        std::vector<Ort::Float16_t>& blob
);

void decode_yolo_output(
        const cv::Mat& output,
        std::size_t class_count,
        float scale,
        float confidence_threshold,
        float iou_threshold,
        NMS_option mode,
        std::vector<yolo_single_res>& results
);

class BAAS_Yolo_v8 {
public:
    BAAS_Yolo_v8() = default;
    ~BAAS_Yolo_v8() = default;

    BAAS_Yolo_v8(const BAAS_Yolo_v8&) = delete;
    BAAS_Yolo_v8& operator=(const BAAS_Yolo_v8&) = delete;

    void preprocess_input_image(
            const cv::Mat& In,
            cv::Mat& Out
    ) const;

    [[nodiscard]] float preprocess_input_image_with_scale(
            const cv::Mat& In,
            cv::Mat& Out
    ) const;

    void init_model(const yolo_d& d);

    void init_model(
            const yolo_d& d,
            const std::vector<std::string>& model_classes
    );

    void run_session(
            const cv::Mat& In,
            yolo_res& Out,
            NMS_option nms_op = NO_NMS
    ) const;

    void warm_up() const;

    [[nodiscard]] const std::vector<std::string>& get_classes() const noexcept
    {
        return classes;
    }

    [[nodiscard]] std::pair<int, int> get_img_size() const noexcept
    {
        return img_size;
    }

private:
    template <typename Scalar>
    void _tensor_process(
            std::vector<Scalar>& blob,
            float resize_scale,
            yolo_res& Out,
            NMS_option nms_op
    ) const;

    std::vector<std::string> classes;
    std::filesystem::path model_path;
    std::filesystem::path yaml_path;
    yolo_model_type type = YOLO_DETECT_V8;

    OrtSessionRunner runner_;
    Ort::MemoryInfo memory_info_ = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeCPU);

    std::pair<int, int> img_size = {640, 640};
    std::vector<std::int64_t> inputNodeDims = {1, 3, 640, 640};
    std::size_t tensor_size = 0;
    float rect_confidence_threshold = 0.6f;
    float iou_threshold = 0.5f;
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_YOLO_BAAS_YOLO_H_
