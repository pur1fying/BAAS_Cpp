#include "ocr/AngleNet.h"

#include <array>
#include <cassert>
#include <cstdint>
#include <functional>
#include <numeric>

#include "ocr/OcrUtils.h"

BAAS_NAMESPACE_BEGIN

namespace {

Angle scoreToAngle(const std::vector<float>& outputData)
{
    int maxIndex = 0;
    float maxScore = 0.0f;
    for (std::size_t i = 0; i < outputData.size(); ++i) {
        if (outputData[i] > maxScore) {
            maxScore = outputData[i];
            maxIndex = static_cast<int>(i);
        }
    }
    return Angle{maxIndex, maxScore, 0.0};
}

} // namespace

AngleNet::AngleNet()
{
    run_config_.component_tag = "Cls";
}

void AngleNet::configure(
        const std::filesystem::path& model_path,
        int gpu_id,
        int num_thread,
        bool enable_cpu_memory_arena
)
{
    modelPath = model_path;
    run_config_.gpu_id = gpu_id;
    run_config_.num_thread = num_thread;
    run_config_.enable_cpu_memory_arena = enable_cpu_memory_arena;
}

void AngleNet::set_gpu_id(int gpu_id)
{
    run_config_.gpu_id = gpu_id;
}

void AngleNet::set_num_thread(int num_thread)
{
    run_config_.num_thread = num_thread;
}

void AngleNet::set_cpu_memory_arena(bool state)
{
    run_config_.enable_cpu_memory_arena = state;
}

void AngleNet::initModel()
{
    initModel(modelPath);
}

void AngleNet::initModel(const std::filesystem::path& path)
{
    modelPath = path;
    runner_.load_session(path, run_config_);
}

Angle AngleNet::getAngle(const cv::Mat& src) const
{
    std::vector<float> inputTensorValues = substractMeanNormalize(src, meanValues, normValues);
    const std::array<std::int64_t, 4> inputShape{1, src.channels(), src.rows, src.cols};
    auto memoryInfo = Ort::MemoryInfo::CreateCpu(OrtDeviceAllocator, OrtMemTypeCPU);
    Ort::Value inputTensor = Ort::Value::CreateTensor<float>(
            memoryInfo,
            inputTensorValues.data(),
            inputTensorValues.size(),
            inputShape.data(),
            inputShape.size()
    );
    assert(inputTensor.IsTensor());

    auto outputTensor = runner_.run(&inputTensor, 1);
    assert(outputTensor.size() == 1 && outputTensor.front().IsTensor());

    const std::vector<std::int64_t> outputShape = outputTensor[0].GetTensorTypeAndShapeInfo().GetShape();
    const std::int64_t outputCount = std::accumulate(
            outputShape.begin(),
            outputShape.end(),
            std::int64_t{1},
            std::multiplies<std::int64_t>()
    );
    const float* floatArray = outputTensor.front().GetTensorData<float>();
    std::vector<float> outputData(floatArray, floatArray + outputCount);
    return scoreToAngle(outputData);
}

std::vector<Angle> AngleNet::getAngles(
        const std::vector<cv::Mat>& partImgs,
        bool doAngle,
        bool mostAngle
) const
{
    const std::size_t size = partImgs.size();
    std::vector<Angle> angles(size);
    if (doAngle) {
        for (std::size_t i = 0; i < size; ++i) {
            const double startAngle = getCurrentTime();
            cv::Mat angleImg;
            cv::resize(partImgs[i], angleImg, cv::Size(dstWidth, dstHeight));
            Angle angle = getAngle(angleImg);
            angle.time = getCurrentTime() - startAngle;
            angles[i] = angle;
        }
    } else {
        for (std::size_t i = 0; i < size; ++i) {
            angles[i] = Angle{-1, 0.0f, 0.0};
        }
    }

    if (doAngle && mostAngle && !angles.empty()) {
        const auto angleIndexes = getAngleIndexes(angles);
        const double sum = std::accumulate(angleIndexes.begin(), angleIndexes.end(), 0.0);
        const double halfPercent = static_cast<double>(angles.size()) / 2.0;
        const int mostAngleIndex = (sum < halfPercent) ? 0 : 1;
        for (auto& angle : angles) {
            angle.index = mostAngleIndex;
        }
    }

    return angles;
}

BAAS_NAMESPACE_END
