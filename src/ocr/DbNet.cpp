#include "ocr/DbNet.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>

#include "BAASExceptions.h"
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

cv::Mat db_probability_mask(
        const cv::Mat& probabilities,
        float threshold
)
{
    // Match truncation to bytes followed by a strict threshold, without copying the map.
    const float cutoff = static_cast<float>(std::floor(static_cast<double>(threshold) * 255.0) + 1.0) / 255.0f;
    cv::Mat mask;
    cv::compare(probabilities, cutoff, mask, cv::CMP_GE);
    return mask;
}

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
    const cv::Mat* input_img = &src;
    if (src.cols != s.dstWidth || src.rows != s.dstHeight) {
        cv::resize(src, srcResize, cv::Size(s.dstWidth, s.dstHeight));
        input_img = &srcResize;
    }
    thread_local std::vector<float> input;
    normalize_ocr_input(*input_img, meanValues, normValues, input);
    const std::array<std::int64_t, 4> shape{1, 3, input_img->rows, input_img->cols};
    auto memory = Ort::MemoryInfo::CreateCpu(OrtDeviceAllocator, OrtMemTypeCPU);
    auto tensor = Ort::Value::CreateTensor<float>(
            memory,
            input.data(),
            input.size(),
            shape.data(),
            shape.size()
    );
    auto output = runner_.run(&tensor, 1);
    const auto info = output.at(0).GetTensorTypeAndShapeInfo();
    const auto dims = info.GetShape();
    constexpr auto max_dim = (std::numeric_limits<int>::max)();
    if (info.GetElementType() != ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT ||
        dims.size() != 4 || dims[0] != 1 || dims[1] != 1 ||
        dims[2] <= 0 || dims[2] > max_dim || dims[3] <= 0 || dims[3] > max_dim) {
        throw RuntimeError("Unexpected detection output tensor.");
    }

    // The ORT tensor owns this probability map until findRsBoxes has returned.
    const cv::Mat predMat(
            static_cast<int>(dims[2]),
            static_cast<int>(dims[3]),
            CV_32F,
            output.front().GetTensorMutableData<float>()
    );
    const cv::Mat thresholdMat = db_probability_mask(predMat, boxThresh);

    cv::Mat dilateMat;
    cv::Mat dilateElement = cv::getStructuringElement(cv::MORPH_RECT, cv::Size(2, 2));
    cv::dilate(thresholdMat, dilateMat, dilateElement);

    return findRsBoxes(predMat, dilateMat, s, boxScoreThresh, unClipRatio);
}

BAAS_NAMESPACE_END
