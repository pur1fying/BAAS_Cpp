#include "ocr/DbNet.h"

#include <algorithm>
#include <array>
#include <cassert>
#include <cstdint>
#include <functional>
#include <numeric>

#include "ocr/OcrUtils.h"

BAAS_NAMESPACE_BEGIN

namespace {

std::vector<TextBox> findRsBoxes(
        const cv::Mat& predMat,
        const cv::Mat& dilateMat,
        const ScaleParam& s,
        float boxScoreThresh,
        float unClipRatio
)
{
    constexpr int longSideThresh = 3;
    constexpr std::size_t maxCandidates = 1000;

    std::vector<std::vector<cv::Point>> contours;
    std::vector<cv::Vec4i> hierarchy;

    cv::findContours(
            dilateMat,
            contours,
            hierarchy,
            cv::RETR_LIST,
            cv::CHAIN_APPROX_SIMPLE
    );

    const std::size_t numContours = (std::min)(contours.size(), maxCandidates);
    std::vector<TextBox> rsBoxes;

    for (std::size_t i = 0; i < numContours; ++i) {
        if (contours[i].size() <= 2) {
            continue;
        }
        cv::RotatedRect minAreaRect = cv::minAreaRect(contours[i]);

        float longSide = 0.0f;
        std::vector<cv::Point2f> minBoxes = getMinBoxes(minAreaRect, longSide);
        if (longSide < longSideThresh) {
            continue;
        }

        const float boxScore = boxScoreFast(minBoxes, predMat);
        if (boxScore < boxScoreThresh) {
            continue;
        }

        cv::RotatedRect clipRect = unClip(minBoxes, unClipRatio);
        if (clipRect.size.height < 1.001f && clipRect.size.width < 1.001f) {
            continue;
        }

        std::vector<cv::Point2f> clipMinBoxes = getMinBoxes(clipRect, longSide);
        if (longSide < longSideThresh + 2) {
            continue;
        }

        std::vector<cv::Point> intClipMinBoxes;
        intClipMinBoxes.reserve(clipMinBoxes.size());
        for (const auto& clipMinBox : clipMinBoxes) {
            const float x = clipMinBox.x / s.ratioWidth;
            const float y = clipMinBox.y / s.ratioHeight;
            const int ptX = (std::min)((std::max)(static_cast<int>(x), 0), s.srcWidth - 1);
            const int ptY = (std::min)((std::max)(static_cast<int>(y), 0), s.srcHeight - 1);
            intClipMinBoxes.emplace_back(ptX, ptY);
        }
        rsBoxes.push_back(TextBox{std::move(intClipMinBoxes), boxScore});
    }
    std::reverse(rsBoxes.begin(), rsBoxes.end());
    return rsBoxes;
}

} // namespace

DbNet::DbNet()
{
    run_config_.component_tag = "Det";
}

void DbNet::configure(
        const std::filesystem::path& model_path,
        int gpu_id,
        int num_thread,
        bool enable_cpu_memory_arena
)
{
    std::lock_guard<std::mutex> lock(init_mutex_);
    runner_.reset();
    initialized_.store(false, std::memory_order_release);
    modelPath = model_path;
    run_config_.gpu_id = gpu_id;
    run_config_.num_thread = num_thread;
    run_config_.enable_cpu_memory_arena = enable_cpu_memory_arena;
}

void DbNet::set_gpu_id(int gpu_id)
{
    std::lock_guard<std::mutex> lock(init_mutex_);
    run_config_.gpu_id = gpu_id;
}

void DbNet::set_num_thread(int num_thread)
{
    std::lock_guard<std::mutex> lock(init_mutex_);
    run_config_.num_thread = num_thread;
}

void DbNet::set_cpu_memory_arena(bool state)
{
    std::lock_guard<std::mutex> lock(init_mutex_);
    run_config_.enable_cpu_memory_arena = state;
}

void DbNet::ensure_initialized() const
{
    if (initialized_.load(std::memory_order_acquire)) {
        return;
    }
    std::lock_guard<std::mutex> lock(init_mutex_);
    if (initialized_.load(std::memory_order_relaxed)) {
        return;
    }
    // Load the ONNX session on first detection call; if loading throws, initialized_ stays false for retry.
    runner_.load_session(modelPath, run_config_);
    initialized_.store(true, std::memory_order_release);
}

void DbNet::initModel()
{
    ensure_initialized();
}

void DbNet::initModel(const std::filesystem::path& path)
{
    std::lock_guard<std::mutex> lock(init_mutex_);
    runner_.reset();
    initialized_.store(false, std::memory_order_release);
    modelPath = path;
    runner_.load_session(modelPath, run_config_);
    initialized_.store(true, std::memory_order_release);
}

std::vector<TextBox> DbNet::getTextBoxes(
        const cv::Mat& src,
        const ScaleParam& s,
        float boxScoreThresh,
        float boxThresh,
        float unClipRatio
) const
{
    ensure_initialized();

    cv::Mat srcResize;
    cv::resize(src, srcResize, cv::Size(s.dstWidth, s.dstHeight));
    std::vector<float> inputTensorValues = substractMeanNormalize(srcResize, meanValues, normValues);
    const std::array<std::int64_t, 4> inputShape{1, srcResize.channels(), srcResize.rows, srcResize.cols};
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

    const int outHeight = static_cast<int>(outputShape[2]);
    const int outWidth = static_cast<int>(outputShape[3]);
    const auto area = static_cast<std::size_t>(outHeight) * static_cast<std::size_t>(outWidth);

    std::vector<float> predData(area, 0.0f);
    std::vector<unsigned char> cbufData(area, ' ');

    for (std::size_t i = 0; i < area; ++i) {
        predData[i] = outputData[i];
        cbufData[i] = static_cast<unsigned char>(outputData[i] * 255.0f);
    }

    cv::Mat predMat(outHeight, outWidth, CV_32F, predData.data());
    cv::Mat cBufMat(outHeight, outWidth, CV_8UC1, cbufData.data());

    constexpr double maxValue = 255.0;
    const double threshold = static_cast<double>(boxThresh) * 255.0;
    cv::Mat thresholdMat;
    cv::threshold(cBufMat, thresholdMat, threshold, maxValue, cv::THRESH_BINARY);

    cv::Mat dilateMat;
    cv::Mat dilateElement = cv::getStructuringElement(cv::MORPH_RECT, cv::Size(2, 2));
    cv::dilate(thresholdMat, dilateMat, dilateElement);

    return findRsBoxes(predMat, dilateMat, s, boxScoreThresh, unClipRatio);
}

BAAS_NAMESPACE_END
