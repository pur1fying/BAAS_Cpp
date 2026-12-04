#include "yolo/BAAS_yolo.h"

#include <chrono>
#include <exception>
#include <fstream>
#include <map>
#include <sstream>

#include <opencv2/imgproc.hpp>

#include "BAASExceptions.h"
#include "BAASLogger.h"
#include "utils/BAASImageUtil.h"

BAAS_NAMESPACE_BEGIN

namespace {

double current_time_ms() noexcept
{
    return static_cast<double>(cv::getTickCount()) / cv::getTickFrequency() * 1000.0;
}

template <typename Scalar>
void fill_blob_from_image(
        const cv::Mat& img,
        std::vector<Scalar>& blob
)
{
    const int channels = img.channels();
    const int img_height = img.rows;
    const int img_width = img.cols;

    for (int c = 0; c < channels; ++c) {
        for (int h = 0; h < img_height; ++h) {
            for (int w = 0; w < img_width; ++w) {
                const std::size_t idx = static_cast<std::size_t>(c) * img_width * img_height +
                                        static_cast<std::size_t>(h) * img_width +
                                        static_cast<std::size_t>(w);
                blob[idx] = Scalar(static_cast<float>(img.at<cv::Vec3b>(h, w)[c]) / 255.0f);
            }
        }
    }
}

} // namespace

void BAAS_Yolo_v8::preprocess_input_image(
        const cv::Mat& In,
        cv::Mat& Out
)
{
    if (In.channels() == 3) {
        cv::cvtColor(In, Out, cv::COLOR_BGR2RGB);
    } else {
        cv::cvtColor(In, Out, cv::COLOR_GRAY2RGB);
    }

    switch (type) {
        case YOLO_DETECT_V8:
        case YOLO_DETECT_V8_HALF: {
            if (In.cols >= In.rows) {
                resize_scales = static_cast<float>(In.cols) / static_cast<float>(img_size.first);
                cv::resize(
                        Out,
                        Out,
                        cv::Size(img_size.first, static_cast<int>(static_cast<float>(In.rows) / resize_scales))
                );
            } else {
                resize_scales = static_cast<float>(In.rows) / static_cast<float>(img_size.first);
                cv::resize(
                        Out,
                        Out,
                        cv::Size(static_cast<int>(static_cast<float>(In.cols) / resize_scales), img_size.second)
                );
            }
            cv::Mat tempImg = cv::Mat::zeros(img_size.first, img_size.second, CV_8UC3);
            Out.copyTo(tempImg(cv::Rect(0, 0, Out.cols, Out.rows)));
            Out = std::move(tempImg);
            break;
        }
    }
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
        if (d.modelType == YOLO_DETECT_V8_HALF) {
            if (d.gpu_id < 0) {
                if (BAASGlobalLogger != nullptr) {
                    BAASGlobalLogger->BAASError("Fp16 model must use GPU Infer");
                }
                throw RuntimeError("Fp16 model must use GPU Infer");
            }
#ifndef __CUDA__
            if (BAASGlobalLogger != nullptr) {
                BAASGlobalLogger->BAASError("FP16 YOLO model requires a CUDA-enabled build.");
            }
            throw RuntimeError("FP16 YOLO model requires a CUDA-enabled build.");
#endif
        }

        rect_confidence_threshold = d.rect_threshold;
        iou_threshold = d.iou_threshold;
        img_size = d.img_size;
        if (img_size.first <= 0 || img_size.second <= 0) {
            throw ValueError("Invalid YOLO image size.");
        }
        inputNodeDims = {1, 3, img_size.first, img_size.second};
        tensor_size = 3ULL * static_cast<std::size_t>(img_size.first) * static_cast<std::size_t>(img_size.second);

        type = d.modelType;
        gpu_id = d.gpu_id;
        num_thread = d.num_thread;
        model_path = d.model_path;
        yaml_path = d.yaml_path;

        if (!model_classes.empty()) {
            classes = model_classes;
        } else {
            _init_yaml();
        }

        OrtRunConfig ort_cfg;
        ort_cfg.gpu_id = gpu_id;
        ort_cfg.num_thread = num_thread;
        ort_cfg.enable_cpu_memory_arena = d.enable_cpu_memory_arena;
        ort_cfg.component_tag = "YOLO";
        runner_.load_session(model_path, ort_cfg);

        fp32_blob_.clear();
        fp16_blob_.clear();
        switch (type) {
            case YOLO_DETECT_V8:
                fp32_blob_.assign(tensor_size, 0.0f);
                break;
            case YOLO_DETECT_V8_HALF:
                fp16_blob_.assign(tensor_size, Ort::Float16_t{});
                break;
        }
    } catch (const BAASException& e) {
        if (BAASGlobalLogger != nullptr) {
            BAASGlobalLogger->BAASError("Failed to Init YOLO Model.");
            BAASGlobalLogger->BAASError(e.what());
        }
        throw RuntimeError(std::string("Failed to Init YOLO Model: ") + e.what());
    } catch (const std::exception& e) {
        if (BAASGlobalLogger != nullptr) {
            BAASGlobalLogger->BAASError("Failed to Init YOLO Model.");
            BAASGlobalLogger->BAASError(e.what());
        }
        throw RuntimeError(std::string("Failed to Init YOLO Model: ") + e.what());
    }
}

void BAAS_Yolo_v8::run_session(
        const cv::Mat& In,
        yolo_res& Out,
        NMS_option nms_op
)
{
    if (!runner_.is_loaded()) {
        throw RuntimeError("BAAS_Yolo_v8::run_session called before init_model.");
    }
    Out.results.clear();
    Out.time_info.pre_t = current_time_ms();
    cv::Mat processed_img;
    preprocess_input_image(In, processed_img);
    switch (type) {
        case YOLO_DETECT_V8: {
            fill_blob_from_image(processed_img, fp32_blob_);
            _tensor_process(fp32_blob_, Out, nms_op);
            break;
        }
        case YOLO_DETECT_V8_HALF: {
#ifdef __CUDA__
            fill_blob_from_image(processed_img, fp16_blob_);
            _tensor_process(fp16_blob_, Out, nms_op);
            break;
#else
            throw RuntimeError("FP16 YOLO model requires a CUDA-enabled build.");
#endif
        }
    }
}

void BAAS_Yolo_v8::warm_up()
{
    if (!runner_.is_loaded()) {
        throw RuntimeError("BAAS_Yolo_v8::warm_up called before init_model.");
    }
    cv::Mat In = cv::Mat::zeros(cv::Size(img_size.first, img_size.second), CV_8UC3);
    cv::Mat processedImg;
    preprocess_input_image(In, processedImg);
    switch (type) {
        case YOLO_DETECT_V8: {
            fill_blob_from_image(processedImg, fp32_blob_);
            Ort::Value input_tensor = Ort::Value::CreateTensor<float>(
                    memory_info_,
                    fp32_blob_.data(),
                    fp32_blob_.size(),
                    inputNodeDims.data(),
                    inputNodeDims.size()
            );
            (void)runner_.run(&input_tensor, 1);
            break;
        }
        case YOLO_DETECT_V8_HALF: {
#ifdef __CUDA__
            fill_blob_from_image(processedImg, fp16_blob_);
            Ort::Value input_tensor = Ort::Value::CreateTensor<Ort::Float16_t>(
                    memory_info_,
                    fp16_blob_.data(),
                    fp16_blob_.size(),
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
        yolo_res& Out,
        NMS_option nms_op
)
{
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

    const std::vector<std::int64_t> outputNodeDims =
            outputTensor.front().GetTypeInfo().GetTensorTypeAndShapeInfo().GetShape();
    auto* output = outputTensor.front().GetTensorMutableData<Scalar>();

    const int signalResultNum = static_cast<int>(outputNodeDims[1]);
    const int strideNum = static_cast<int>(outputNodeDims[2]);
    cv::Mat rawData;
    if (type == YOLO_DETECT_V8) {
        rawData = cv::Mat(signalResultNum, strideNum, CV_32F, output);
    } else {
        rawData = cv::Mat(signalResultNum, strideNum, CV_16F, output);
        rawData.convertTo(rawData, CV_32F);
    }
    rawData = rawData.t();

    const auto* data = reinterpret_cast<const float*>(rawData.data);
    switch (nms_op) {
        case GROUP_NMS:
            _get_group_num_Out(strideNum, signalResultNum, data, Out);
            break;
        case WHOLE_NMS:
            _get_whole_nms_Out(strideNum, signalResultNum, data, Out);
            break;
        case NO_NMS:
            _get_no_nms_Out(strideNum, signalResultNum, data, Out);
            break;
    }

    const double t_end = current_time_ms();
    Out.time_info.pre_t = Out.time_info.infer_t - Out.time_info.pre_t;
    Out.time_info.infer_t = Out.time_info.post_t - Out.time_info.infer_t;
    Out.time_info.post_t = t_end - Out.time_info.post_t;
}

void BAAS_Yolo_v8::_init_yaml()
{
    std::ifstream file(yaml_path);
    if (!file.is_open()) {
        throw PathError("Yolo Config File Not Found: " + yaml_path.string());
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
    classes = std::move(names);
}

void BAAS_Yolo_v8::_get_group_num_Out(
        int strideNum,
        int signalResultNum,
        const float* data,
        yolo_res& Out
) const
{
    std::map<int, std::vector<int>> m_class_ids;
    std::map<int, std::vector<float>> m_confidences;
    std::map<int, std::vector<cv::Rect>> m_boxes;

    for (int i = 0; i < strideNum; ++i) {
        const float* classesScores = data + 4;
        cv::Mat scores(1, static_cast<int>(classes.size()), CV_32FC1, const_cast<float*>(classesScores));
        cv::Point class_id;
        double maxClassScore = 0.0;
        cv::minMaxLoc(scores, nullptr, &maxClassScore, nullptr, &class_id);
        if (maxClassScore > rect_confidence_threshold) {
            m_confidences[class_id.x].push_back(static_cast<float>(maxClassScore));
            m_class_ids[class_id.x].push_back(class_id.x);
            const float x = data[0];
            const float y = data[1];
            const float w = data[2];
            const float h = data[3];

            const int left = static_cast<int>((x - 0.5f * w) * resize_scales);
            const int top = static_cast<int>((y - 0.5f * h) * resize_scales);
            const int width = static_cast<int>(w * resize_scales);
            const int height = static_cast<int>(h * resize_scales);
            m_boxes[class_id.x].emplace_back(left, top, width, height);
        }
        data += signalResultNum;
    }

    std::vector<int> nmsResult;
    for (auto& [cls_id, cls_boxes] : m_boxes) {
        BAASImageUtil::nms_boxes(
                cls_boxes,
                m_confidences[cls_id],
                rect_confidence_threshold,
                iou_threshold,
                nmsResult
        );
        for (int idx : nmsResult) {
            Out.results.push_back(yolo_single_res{
                    cls_id,
                    m_confidences[cls_id][idx],
                    cls_boxes[idx]
            });
        }
    }
}

void BAAS_Yolo_v8::_get_whole_nms_Out(
        int strideNum,
        int signalResultNum,
        const float* data,
        yolo_res& Out
) const
{
    std::vector<int> class_ids;
    std::vector<float> confidences;
    std::vector<cv::Rect> boxes;
    for (int i = 0; i < strideNum; ++i) {
        const float* classesScores = data + 4;
        cv::Mat scores(1, static_cast<int>(classes.size()), CV_32FC1, const_cast<float*>(classesScores));
        cv::Point class_id;
        double maxClassScore = 0.0;
        cv::minMaxLoc(scores, nullptr, &maxClassScore, nullptr, &class_id);
        if (maxClassScore > rect_confidence_threshold) {
            confidences.push_back(static_cast<float>(maxClassScore));
            class_ids.push_back(class_id.x);
            const float x = data[0];
            const float y = data[1];
            const float w = data[2];
            const float h = data[3];

            const int left = static_cast<int>((x - 0.5f * w) * resize_scales);
            const int top = static_cast<int>((y - 0.5f * h) * resize_scales);
            const int width = static_cast<int>(w * resize_scales);
            const int height = static_cast<int>(h * resize_scales);
            boxes.emplace_back(left, top, width, height);
        }
        data += signalResultNum;
    }

    std::vector<int> nmsResult;
    BAASImageUtil::nms_boxes(boxes, confidences, rect_confidence_threshold, iou_threshold, nmsResult);
    for (int idx : nmsResult) {
        Out.results.push_back(yolo_single_res{
                class_ids[idx],
                confidences[idx],
                boxes[idx]
        });
    }
}

void BAAS_Yolo_v8::_get_no_nms_Out(
        int strideNum,
        int signalResultNum,
        const float* data,
        yolo_res& Out
) const
{
    for (int i = 0; i < strideNum; ++i) {
        const float* classesScores = data + 4;
        cv::Mat scores(1, static_cast<int>(classes.size()), CV_32FC1, const_cast<float*>(classesScores));
        cv::Point class_id;
        double maxClassScore = 0.0;
        cv::minMaxLoc(scores, nullptr, &maxClassScore, nullptr, &class_id);
        if (maxClassScore > rect_confidence_threshold) {
            const float x = data[0];
            const float y = data[1];
            const float w = data[2];
            const float h = data[3];

            const int left = static_cast<int>((x - 0.5f * w) * resize_scales);
            const int top = static_cast<int>((y - 0.5f * h) * resize_scales);
            const int width = static_cast<int>(w * resize_scales);
            const int height = static_cast<int>(h * resize_scales);
            Out.results.push_back(yolo_single_res{
                    class_id.x,
                    static_cast<float>(maxClassScore),
                    cv::Rect(left, top, width, height)
            });
        }
        data += signalResultNum;
    }
}

BAAS_NAMESPACE_END
