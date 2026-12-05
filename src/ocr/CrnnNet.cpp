#include "ocr/CrnnNet.h"

#include <algorithm>
#include <array>
#include <cassert>
#include <cstdint>
#include <fstream>
#include <functional>
#include <iterator>
#include <numeric>

#include "BAASExceptions.h"
#include "BAASLogger.h"
#include "ocr/OcrUtils.h"

BAAS_NAMESPACE_BEGIN

namespace {

template <class ForwardIterator>
std::size_t argmax(
        ForwardIterator first,
        ForwardIterator last
)
{
    return static_cast<std::size_t>(std::distance(first, std::max_element(first, last)));
}

} // namespace

CrnnNet::CrnnNet()
{
    run_config_.component_tag = "Rec";
}

void CrnnNet::configure(
        const std::filesystem::path& model_path,
        const std::filesystem::path& keys_path,
        int gpu_id,
        int num_thread,
        bool enable_cpu_memory_arena
)
{
    modelPath = model_path;
    keyDictPath = keys_path;
    run_config_.gpu_id = gpu_id;
    run_config_.num_thread = num_thread;
    run_config_.enable_cpu_memory_arena = enable_cpu_memory_arena;
}

void CrnnNet::set_gpu_id(int gpu_id)
{
    run_config_.gpu_id = gpu_id;
}

void CrnnNet::set_num_thread(int num_thread)
{
    run_config_.num_thread = num_thread;
}

void CrnnNet::set_cpu_memory_arena(bool state)
{
    run_config_.enable_cpu_memory_arena = state;
}

void CrnnNet::initModel()
{
    initModel(modelPath, keyDictPath);
}

void CrnnNet::initModel(
        const std::filesystem::path& path,
        const std::filesystem::path& keysPath
)
{
    modelPath = path;
    keyDictPath = keysPath;
    runner_.load_session(path, run_config_);

    std::ifstream in(keysPath);
    if (!in.is_open()) {
        if (BAASGlobalLogger != nullptr) {
            BAASGlobalLogger->BAASError("keys.txt not found: " + keysPath.string());
        }
        throw PathError("CrnnNet dictionary file not found: " + keysPath.string());
    }

    std::string line;
    keys.clear();
    character2Index.clear();
    keys.emplace_back("#");
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        keys.push_back(line);
        if (character2Index.find(line) != character2Index.end()) {
            if (BAASGlobalLogger != nullptr) {
                BAASGlobalLogger->BAASError("keys.txt has duplicate keys");
            }
            return;
        }
        character2Index[line] = keys.size() - 1;
    }
    in.close();
    keys.emplace_back(" ");
    character2Index[" "] = keys.size() - 1;
}

TextLine CrnnNet::scoreToTextLine(
        const std::vector<float>& outputData,
        std::size_t h,
        std::size_t w
) const
{
    const auto keySize = keys.size();
    const auto dataSize = outputData.size();
    std::string strRes;
    std::vector<float> scores;
    std::size_t lastIndex = 0;

    for (std::size_t i = 0; i < h; ++i) {
        const std::size_t start = i * w;
        std::size_t stop = (i + 1) * w;
        if (stop > dataSize - 1) {
            stop = (i + 1) * w - 1;
        }
        const std::size_t maxIndex = argmax(&outputData[start], &outputData[stop]);
        const float maxValue = *std::max_element(&outputData[start], &outputData[stop]);

        if (maxIndex > 0 && maxIndex < keySize && !(i > 0 && maxIndex == lastIndex)) {
            scores.emplace_back(maxValue);
            strRes.append(keys[maxIndex]);
        }
        lastIndex = maxIndex;
    }
    return TextLine{std::move(strRes), std::move(scores), 0.0};
}

TextLine CrnnNet::scoreToTextLine(
        const std::vector<float>& outputData,
        std::size_t h,
        std::size_t w,
        const std::vector<std::size_t>& enabledIndexes
) const
{
    if (enabledIndexes.empty()) {
        return TextLine{};
    }
    const auto keySize = keys.size();
    std::string strRes;
    std::vector<float> scores;
    std::size_t lastIndex = 0;

    std::vector<float> enabledScores;
    enabledScores.reserve(h * enabledIndexes.size());
    for (std::size_t i = 0; i < h; ++i) {
        for (std::size_t j = 0; j < enabledIndexes.size(); ++j) {
            enabledScores.push_back(outputData[i * w + enabledIndexes[j]]);
        }
    }

    w = enabledIndexes.size();
    const std::size_t dataSize = enabledScores.size();
    for (std::size_t i = 0; i < h; ++i) {
        const std::size_t start = i * w;
        std::size_t stop = (i + 1) * w;
        if (stop > dataSize - 1) {
            stop = (i + 1) * w - 1;
        }
        const std::size_t maxIndex = argmax(&enabledScores[start], &enabledScores[stop]);
        const float maxValue = *std::max_element(&enabledScores[start], &enabledScores[stop]);

        if (maxIndex > 0 && maxIndex < enabledIndexes.size() && enabledIndexes[maxIndex] < keySize &&
            !(i > 0 && maxIndex == lastIndex)) {
            scores.emplace_back(maxValue);
            strRes.append(keys[enabledIndexes[maxIndex]]);
        }
        lastIndex = maxIndex;
    }
    return TextLine{std::move(strRes), std::move(scores), 0.0};
}

TextLine CrnnNet::getTextLine(const cv::Mat& src) const
{
    const float scale = static_cast<float>(dstHeight) / static_cast<float>(src.rows);
    const int dstWidth = (std::max)(1, static_cast<int>(static_cast<float>(src.cols) * scale));
    cv::Mat srcResize;
    cv::resize(src, srcResize, cv::Size(dstWidth, dstHeight));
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
    return scoreToTextLine(
            outputData,
            static_cast<std::size_t>(outputShape[1]),
            static_cast<std::size_t>(outputShape[2])
    );
}

TextLine CrnnNet::getTextLine(
        const cv::Mat& src,
        const std::vector<std::size_t>& enabledIndexes
) const
{
    const float scale = static_cast<float>(dstHeight) / static_cast<float>(src.rows);
    const int dstWidth = (std::max)(1, static_cast<int>(static_cast<float>(src.cols) * scale));
    cv::Mat srcResize;
    cv::resize(src, srcResize, cv::Size(dstWidth, dstHeight));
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
    return scoreToTextLine(
            outputData,
            static_cast<std::size_t>(outputShape[1]),
            static_cast<std::size_t>(outputShape[2]),
            enabledIndexes
    );
}

std::vector<TextLine> CrnnNet::getTextLines(
        std::vector<cv::Mat>& partImg
) const
{
    const auto size = partImg.size();
    std::vector<TextLine> textLines(size);
    for (std::size_t i = 0; i < size; ++i) {
        cv::flip(partImg[i], partImg[i], 1);
        cv::flip(partImg[i], partImg[i], 1);
        const double startCrnnTime = getCurrentTime();
        TextLine textLine = getTextLine(partImg[i]);
        textLine.time = getCurrentTime() - startCrnnTime;
        textLines[i] = std::move(textLine);
    }
    return textLines;
}

std::vector<TextLine> CrnnNet::getTextLines(
        std::vector<cv::Mat>& partImg,
        const std::vector<std::string>& candidates
) const
{
    const auto size = partImg.size();
    std::vector<TextLine> textLines(size);
    std::vector<std::size_t> enabledIndexes;
    getTextIndexes(candidates, enabledIndexes);
    for (std::size_t i = 0; i < size; ++i) {
        cv::flip(partImg[i], partImg[i], 1);
        cv::flip(partImg[i], partImg[i], 1);
        const double startCrnnTime = getCurrentTime();
        TextLine textLine = getTextLine(partImg[i], enabledIndexes);
        textLine.time = getCurrentTime() - startCrnnTime;
        textLines[i] = std::move(textLine);
    }
    return textLines;
}

void CrnnNet::getTextIndexes(
        const std::vector<std::string>& characters,
        std::vector<std::size_t>& enabledIndexes
) const
{
    enabledIndexes.clear();
    enabledIndexes.push_back(0);
    for (const auto& character : characters) {
        auto it = character2Index.find(character);
        if (it != character2Index.end()) {
            enabledIndexes.push_back(it->second);
        }
    }
}

BAAS_NAMESPACE_END
