#include "yolo/BAAS_yolo.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <exception>
#include <fstream>
#include <limits>
#include <map>
#include <sstream>
#include <type_traits>

#include <opencv2/imgproc.hpp>

#include "BAASExceptions.h"
#include "log/BAASModuleLogger.h"
#include "utils/BAASImageUtil.h"
#include "utils/BAASTextUtil.h"

BAAS_NAMESPACE_BEGIN

namespace {

const auto kLog = baas_get_logger("yolo");

double current_time_ms() noexcept
{
    return static_cast<double>(cv::getTickCount()) / cv::getTickFrequency() * 1000.0;
}

template <typename Scalar>
void pack_rgb_planes(const cv::Mat& rgb, std::vector<Scalar>& blob)
{
    if (rgb.empty() || rgb.type() != CV_8UC3) {
        throw ValueError("YOLO input must be a non-empty RGB image.");
    }
    constexpr int depth = std::is_same_v<Scalar, float> ? CV_32F : CV_16F;
    static_assert(sizeof(Scalar) == CV_ELEM_SIZE1(depth));
    std::array<cv::Mat, 3> planes;
    cv::split(rgb, planes.data());
    blob.resize(planes.size() * rgb.total());
    for (std::size_t channel = 0; channel < planes.size(); ++channel) {
        cv::Mat dst(rgb.size(), depth, blob.data() + channel * rgb.total());
        planes[channel].convertTo(dst, depth, 1.0 / 255.0);
    }
}

struct NmsGroup {
    std::vector<int> classes;
    std::vector<float> scores;
    std::vector<cv::Rect> boxes;
};

struct YoloThreadScratch {
    std::vector<float> fp32_blob;
    std::vector<Ort::Float16_t> fp16_blob;
};

YoloThreadScratch& thread_scratch() noexcept
{
    thread_local YoloThreadScratch scratch;
    return scratch;
}

std::vector<std::string> parse_yaml_classes(const std::filesystem::path& yaml_file)
{
    std::ifstream file(yaml_file);
    if (!file.is_open()) {
        throw PathError("Yolo Config File Not Found: " + BAASTextUtil::path_to_utf8(yaml_file));
    }

    std::string line;
    std::vector<std::string> lines;
    while (std::getline(file, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        lines.push_back(line);
    }

    std::size_t start = 0;
    std::size_t end = 0;
    for (std::size_t i = 0; i < lines.size(); ++i) {
        if (lines[i].find("names:") != std::string::npos) {
            start = i + 1;
        } else if (start > 0 && lines[i].find(':') == std::string::npos) {
            end = i;
            break;
        }
        if (i == lines.size() - 1) {
            end = lines.size();
        }
    }

    std::vector<std::string> names;
    for (std::size_t i = start; i < end; ++i) {
        std::stringstream ss(lines[i]);
        std::string name;
        std::getline(ss, name, ':');
        std::getline(ss, name);
        if (!name.empty() && name.front() == ' ') {
            name.erase(0, 1);
        }
        if (!name.empty()) {
            names.push_back(name);
        }
    }
    return names;
}

} // namespace

void fill_yolo_blob(const cv::Mat& rgb, std::vector<float>& blob)
{
    pack_rgb_planes(rgb, blob);
}

void fill_yolo_blob(const cv::Mat& rgb, std::vector<Ort::Float16_t>& blob)
{
    pack_rgb_planes(rgb, blob);
}

float BAAS_Yolo_v8::preprocess_input_image_with_scale(
        const cv::Mat& In,
        cv::Mat& Out
) const
{
    if (In.empty() || (In.type() != CV_8UC3 && In.type() != CV_8UC1)) {
        throw ValueError("YOLO expects an 8-bit BGR or grayscale image.");
    }
    const auto [height, width] = img_size;
    if (height <= 0 || width <= 0) {
        throw ValueError("Invalid YOLO image size.");
    }
    const float x_scale = static_cast<float>(In.cols) / static_cast<float>(width);
    const float y_scale = static_cast<float>(In.rows) / static_cast<float>(height);
    const float scale = (std::max)(x_scale, y_scale);
    const int cols = x_scale >= y_scale
            ? width
            : std::clamp(static_cast<int>(static_cast<float>(In.cols) / scale), 1, width);
    const int rows = y_scale >= x_scale
            ? height
            : std::clamp(static_cast<int>(static_cast<float>(In.rows) / scale), 1, height);

    cv::Mat resized;
    cv::resize(In, resized, cv::Size(cols, rows));
    cv::Mat canvas = cv::Mat::zeros(height, width, CV_8UC3);
    cv::Mat region = canvas(cv::Rect(0, 0, cols, rows));
    cv::cvtColor(resized, region, In.channels() == 3 ? cv::COLOR_BGR2RGB : cv::COLOR_GRAY2RGB);
    Out = std::move(canvas);
    return scale;
}

void BAAS_Yolo_v8::preprocess_input_image(
        const cv::Mat& In,
        cv::Mat& Out
) const
{
    (void)preprocess_input_image_with_scale(In, Out);
}

void BAAS_Yolo_v8::init_model(const yolo_d& d)
{
    init_model(d, std::vector<std::string>{});
}

void BAAS_Yolo_v8::init_model(
        const yolo_d& d,
        const std::vector<std::string>& model_classes
)
{
    try {
        if (d.modelType != YOLO_DETECT_V8 && d.modelType != YOLO_DETECT_V8_HALF) {
            throw ValueError("Unsupported YOLO model type.");
        }
        if (d.modelType == YOLO_DETECT_V8_HALF) {
            if (d.gpu_id < 0) {
                BAAS_LOG_ERROR(kLog, "yolo.fp16_requires_gpu", "gpu_id", d.gpu_id);
                throw RuntimeError("Fp16 model must use GPU Infer");
            }
#ifndef __CUDA__
            BAAS_LOG_ERROR(kLog, "yolo.fp16_requires_cuda");
            throw RuntimeError("FP16 YOLO model requires a CUDA-enabled build.");
#endif
        }

        if (d.img_size.first <= 0 || d.img_size.second <= 0) {
            throw ValueError("Invalid YOLO image size.");
        }
        const std::uint64_t pixel_count =
                static_cast<std::uint64_t>(d.img_size.first) * static_cast<std::uint64_t>(d.img_size.second);
        if (pixel_count > (std::numeric_limits<std::size_t>::max)() / 3ULL) {
            throw ValueError("YOLO image size overflows tensor buffer.");
        }
        if (!std::isfinite(d.rect_threshold) || d.rect_threshold < 0.0f || d.rect_threshold > 1.0f ||
            !std::isfinite(d.iou_threshold) || d.iou_threshold < 0.0f || d.iou_threshold > 1.0f) {
            throw ValueError("YOLO thresholds must be finite values in [0, 1].");
        }

        std::vector<std::string> candidate_classes =
                !model_classes.empty() ? model_classes : parse_yaml_classes(d.yaml_path);
        if (candidate_classes.empty()) {
            throw ValueError("YOLO model classes must not be empty.");
        }

        OrtRunConfig ort_cfg;
        ort_cfg.gpu_id = d.gpu_id;
        ort_cfg.num_thread = (std::max)(1, d.num_thread);
        ort_cfg.enable_cpu_memory_arena = d.enable_cpu_memory_arena;
        ort_cfg.component_tag = "YOLO";

        OrtSessionRunner candidate_runner;
        candidate_runner.load_session(d.model_path, ort_cfg);

        if (d.modelType == YOLO_DETECT_V8_HALF && candidate_runner.degraded_to_cpu()) {
            throw RuntimeError("Fp16 model must use GPU Infer (CUDA unavailable).");
        }
        if (candidate_runner.input_count() != 1 || candidate_runner.output_count() < 1) {
            throw RuntimeError("YOLO ONNX model must expose exactly one input and at least one output.");
        }
        const auto expected_elem_type = d.modelType == YOLO_DETECT_V8_HALF
                ? ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT16
                : ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT;
        const auto actual_elem_type = candidate_runner.input_element_type(0);
        if (actual_elem_type != expected_elem_type) {
            throw RuntimeError("YOLO ONNX model input tensor element type does not match configured modelType.");
        }
        const auto model_in_shape = candidate_runner.input_shape(0);
        if (model_in_shape.size() != 4) {
            throw RuntimeError("YOLO ONNX model input tensor must have rank 4 [N, C, H, W].");
        }
        if (model_in_shape[0] > 0 && model_in_shape[0] != 1) {
            throw RuntimeError("YOLO ONNX model input batch dimension must be 1.");
        }
        if (model_in_shape[1] > 0 && model_in_shape[1] != 3) {
            throw RuntimeError("YOLO ONNX model input channel dimension must be 3.");
        }
        if ((model_in_shape[2] > 0 && model_in_shape[2] != d.img_size.first) ||
            (model_in_shape[3] > 0 && model_in_shape[3] != d.img_size.second)) {
            throw RuntimeError("YOLO ONNX model input dimensions do not match configured img_size.");
        }
        const auto model_out_shape = candidate_runner.output_shape(0);
        if (model_out_shape.size() == 3 && model_out_shape[1] > 0) {
            if (model_out_shape[1] <= 4 ||
                static_cast<std::size_t>(model_out_shape[1] - 4) != candidate_classes.size()) {
                throw RuntimeError("YOLO ONNX model class count does not match configured classes.");
            }
        }

        // Atomic commit: preserve prior state intact if any validation or load step fails.
        runner_ = std::move(candidate_runner);
        classes = std::move(candidate_classes);
        model_path = d.model_path;
        yaml_path = d.yaml_path;
        type = d.modelType;
        img_size = d.img_size;
        inputNodeDims = {1, 3, d.img_size.first, d.img_size.second};
        tensor_size = 3ULL * static_cast<std::size_t>(pixel_count);
        rect_confidence_threshold = d.rect_threshold;
        iou_threshold = d.iou_threshold;
    } catch (const BAASException& e) {
        BAAS_LOG_ERROR(kLog, "yolo.init_failed", "error", e.what());
        throw RuntimeError(std::string("Failed to Init YOLO Model: ") + e.what());
    } catch (const std::exception& e) {
        BAAS_LOG_ERROR(kLog, "yolo.init_failed", "error", e.what());
        throw RuntimeError(std::string("Failed to Init YOLO Model: ") + e.what());
    }
}

void BAAS_Yolo_v8::run_session(
        const cv::Mat& In,
        yolo_res& Out,
        NMS_option nms_op
) const
{
    if (!runner_.is_loaded()) {
        throw RuntimeError("BAAS_Yolo_v8::run_session called before init_model.");
    }
    Out.results.clear();
    Out.time_info.pre_t = current_time_ms();
    cv::Mat processed_img;
    const float resize_scale = preprocess_input_image_with_scale(In, processed_img);
    auto& scratch = thread_scratch();
    switch (type) {
        case YOLO_DETECT_V8: {
            fill_yolo_blob(processed_img, scratch.fp32_blob);
            _tensor_process(scratch.fp32_blob, resize_scale, Out, nms_op);
            break;
        }
        case YOLO_DETECT_V8_HALF: {
#ifdef __CUDA__
            fill_yolo_blob(processed_img, scratch.fp16_blob);
            _tensor_process(scratch.fp16_blob, resize_scale, Out, nms_op);
            break;
#else
            throw RuntimeError("FP16 YOLO model requires a CUDA-enabled build.");
#endif
        }
    }
}

void BAAS_Yolo_v8::warm_up() const
{
    if (!runner_.is_loaded()) {
        throw RuntimeError("BAAS_Yolo_v8::warm_up called before init_model.");
    }
    cv::Mat In = cv::Mat::zeros(img_size.first, img_size.second, CV_8UC3);
    cv::Mat processedImg;
    (void)preprocess_input_image_with_scale(In, processedImg);
    auto& scratch = thread_scratch();
    switch (type) {
        case YOLO_DETECT_V8: {
            fill_yolo_blob(processedImg, scratch.fp32_blob);
            Ort::Value input_tensor = Ort::Value::CreateTensor<float>(
                    memory_info_,
                    scratch.fp32_blob.data(),
                    scratch.fp32_blob.size(),
                    inputNodeDims.data(),
                    inputNodeDims.size()
            );
            (void)runner_.run(&input_tensor, 1);
            break;
        }
        case YOLO_DETECT_V8_HALF: {
#ifdef __CUDA__
            fill_yolo_blob(processedImg, scratch.fp16_blob);
            Ort::Value input_tensor = Ort::Value::CreateTensor<Ort::Float16_t>(
                    memory_info_,
                    scratch.fp16_blob.data(),
                    scratch.fp16_blob.size(),
                    inputNodeDims.data(),
                    inputNodeDims.size()
            );
            (void)runner_.run(&input_tensor, 1);
            break;
#else
            throw RuntimeError("FP16 YOLO model requires a CUDA-enabled build.");
#endif
        }
    }
}

template <typename Scalar>
void BAAS_Yolo_v8::_tensor_process(
        std::vector<Scalar>& blob,
        float resize_scale,
        yolo_res& Out,
        NMS_option nms_op
) const
{
    if (blob.size() != tensor_size) {
        throw RuntimeError("YOLO input tensor size mismatch.");
    }
    Ort::Value inputTensor = Ort::Value::CreateTensor<Scalar>(
            memory_info_,
            blob.data(),
            blob.size(),
            inputNodeDims.data(),
            inputNodeDims.size()
    );
    Out.time_info.infer_t = current_time_ms();

    auto outputTensor = runner_.run(&inputTensor, 1);
    Out.time_info.post_t = current_time_ms();

    if (outputTensor.empty() || !outputTensor.front().IsTensor()) {
        throw RuntimeError("Unexpected YOLO output tensor.");
    }
    const auto info = outputTensor.front().GetTensorTypeAndShapeInfo();
    const auto dims = info.GetShape();
    constexpr auto max_dim = (std::numeric_limits<int>::max)();
    const auto element_type = info.GetElementType();
    if (dims.size() != 3 || dims[0] != 1 || dims[1] <= 4 || dims[1] > max_dim ||
        dims[2] <= 0 || dims[2] > max_dim ||
        static_cast<std::size_t>(dims[1] - 4) != classes.size() ||
        (element_type != ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT &&
         element_type != ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT16)) {
        throw RuntimeError("Unexpected YOLO output tensor.");
    }
    const cv::Mat rows(
            static_cast<int>(dims[1]),
            static_cast<int>(dims[2]),
            element_type == ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT ? CV_32F : CV_16F,
            outputTensor.front().GetTensorMutableRawData()
    );
    decode_yolo_output(
            rows, classes.size(), resize_scale, rect_confidence_threshold, iou_threshold, nms_op, Out.results
    );

    const double t_end = current_time_ms();
    Out.time_info.pre_t = Out.time_info.infer_t - Out.time_info.pre_t;
    Out.time_info.infer_t = Out.time_info.post_t - Out.time_info.infer_t;
    Out.time_info.post_t = t_end - Out.time_info.post_t;
}

void decode_yolo_output(
        const cv::Mat& output,
        std::size_t class_count,
        float scale,
        float confidence_threshold,
        float iou_threshold,
        NMS_option mode,
        std::vector<yolo_single_res>& results
)
{
    if (output.empty() || output.rows <= 4 || class_count == 0 ||
        class_count != static_cast<std::size_t>(output.rows - 4) ||
        (output.type() != CV_32F && output.type() != CV_16F)) {
        throw ValueError("YOLO output must have one row per coordinate and class.");
    }
    if (!std::isfinite(scale) || scale <= 0.0f) {
        throw ValueError("YOLO decode scale must be a finite positive number.");
    }
    if (!std::isfinite(confidence_threshold) || confidence_threshold < 0.0f ||
        !std::isfinite(iou_threshold) || iou_threshold < 0.0f) {
        throw ValueError("YOLO decode thresholds must be finite non-negative numbers.");
    }
    if (mode != GROUP_NMS && mode != WHOLE_NMS && mode != NO_NMS) {
        throw ValueError("Unsupported YOLO NMS option.");
    }

    results.clear();
    cv::Mat rows = output;
    if (rows.type() == CV_16F) {
        output.convertTo(rows, CV_32F);
    }

    // Scan contiguous class rows. Strict comparison preserves the first class on ties
    // while excluding non-finite (+Inf / NaN) confidence scores.
    cv::Mat scores(1, rows.cols, CV_32F, cv::Scalar(confidence_threshold));
    cv::Mat classes(1, rows.cols, CV_32S, cv::Scalar(-1));
    cv::Mat better;
    cv::Mat finite_mask;
    const float pos_inf = std::numeric_limits<float>::infinity();
    for (int row = 4; row < rows.rows; ++row) {
        const cv::Mat values = rows.row(row);
        cv::compare(values, scores, better, cv::CMP_GT);
        if (cv::hasNonZero(better)) {
            cv::compare(values, pos_inf, finite_mask, cv::CMP_LT);
            cv::bitwise_and(better, finite_mask, better);
            if (cv::hasNonZero(better)) {
                values.copyTo(scores, better);
                classes.setTo(row - 4, better);
            }
        }
    }

    const auto* ids = classes.ptr<int>();
    const auto* best = scores.ptr<float>();
    const auto* xs = rows.ptr<float>(0);
    const auto* ys = rows.ptr<float>(1);
    const auto* widths = rows.ptr<float>(2);
    const auto* heights = rows.ptr<float>(3);
    // Keep coordinates and derived x+w / y+h well inside signed int32_t bounds (2^28 = INT_MAX/8 + 0.125).
    constexpr float kMaxCoord = 268435456.0f;
    std::map<int, NmsGroup> groups;
    for (int i = 0; i < rows.cols; ++i) {
        const int id = ids[i];
        if (id < 0 || !std::isfinite(best[i])) {
            continue;
        }
        if (!std::isfinite(xs[i]) || !std::isfinite(ys[i]) ||
            !std::isfinite(widths[i]) || !std::isfinite(heights[i]) ||
            widths[i] <= 0.0f || heights[i] <= 0.0f) {
            continue;
        }
        const float left_f = (xs[i] - 0.5f * widths[i]) * scale;
        const float top_f = (ys[i] - 0.5f * heights[i]) * scale;
        const float width_f = widths[i] * scale;
        const float height_f = heights[i] * scale;
        if (!std::isfinite(left_f) || !std::isfinite(top_f) ||
            !std::isfinite(width_f) || !std::isfinite(height_f) ||
            std::abs(left_f) > kMaxCoord || std::abs(top_f) > kMaxCoord ||
            width_f <= 0.0f || width_f > kMaxCoord ||
            height_f <= 0.0f || height_f > kMaxCoord) {
            continue;
        }
        const int box_w = static_cast<int>(width_f);
        const int box_h = static_cast<int>(height_f);
        if (box_w <= 0 || box_h <= 0) {
            continue;
        }
        const cv::Rect box(
                static_cast<int>(left_f),
                static_cast<int>(top_f),
                box_w,
                box_h
        );
        if (mode == NO_NMS) {
            results.push_back({id, best[i], box});
            continue;
        }
        auto& group = groups[mode == GROUP_NMS ? id : 0];
        group.classes.push_back(id);
        group.scores.push_back(best[i]);
        group.boxes.push_back(box);
    }

    std::vector<int> kept;
    for (const auto& entry : groups) {
        const auto& group = entry.second;
        BAASImageUtil::nms_boxes(
                group.boxes, group.scores, confidence_threshold, iou_threshold, kept
        );
        for (const int index : kept) {
            const auto pos = static_cast<std::size_t>(index);
            results.push_back({group.classes[pos], group.scores[pos], group.boxes[pos]});
        }
    }
}

BAAS_NAMESPACE_END
