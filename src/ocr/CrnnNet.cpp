#include "ocr/CrnnNet.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <fstream>
#include <span>
#include <utility>

#include "BAASExceptions.h"
#include "log/BAASModuleLogger.h"
#include "ocr/OcrUtils.h"
#include "utils/BAASTextUtil.h"

BAAS_NAMESPACE_BEGIN

namespace {

const auto kLog = baas_get_logger("ocr.crnn");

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
        BAAS_LOG_ERROR(kLog, "ocr.crnn.dict_not_found", "path", keysPath);
        throw PathError("CrnnNet dictionary file not found: " + BAASTextUtil::path_to_utf8(keysPath));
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
            BAAS_LOG_ERROR(kLog, "ocr.crnn.dict_duplicate_key", "path", keysPath, "key", line);
            return;
        }
        character2Index[line] = keys.size() - 1;
    }
    in.close();
    keys.emplace_back(" ");
    character2Index[" "] = keys.size() - 1;
}

TextLine decode_ctc_scores(
        std::span<const float> scores,
        std::size_t class_count,
        const std::vector<std::string>& keys,
        std::span<const std::size_t> candidates
)
{
    if (class_count == 0 || scores.size() % class_count != 0) {
        throw ValueError("Invalid CTC score matrix.");
    }
    for (const auto index : candidates) {
        if (index >= class_count) {
            throw ValueError("CTC candidate index out of range.");
        }
    }

    TextLine line;
    std::size_t previous = 0;
    while (!scores.empty()) {
        const auto row = scores.first(class_count);
        scores = scores.subspan(class_count);
        std::size_t best = 0;
        if (candidates.empty()) {
            const auto peak = std::max_element(row.begin(), row.end());
            best = static_cast<std::size_t>(peak - row.begin());
        } else {
            // Scan the requested columns directly, keeping the first index on a tie.
            best = *std::max_element(
                    candidates.begin(),
                    candidates.end(),
                    [row](std::size_t a, std::size_t b) {
                        return row[a] < row[b];
                    }
            );
        }
        if (best != 0 && best < keys.size() && best != previous) {
            line.text.append(keys[best]);
            line.charScores.push_back(row[best]);
        }
        previous = best;
    }
    return line;
}

TextLine CrnnNet::getTextLine(const cv::Mat& src) const
{
    return recognize_line(src, {});
}

TextLine CrnnNet::getTextLine(
        const cv::Mat& src,
        const std::vector<std::size_t>& enabledIndexes
) const
{
    if (enabledIndexes.empty()) {
        return {};
    }
    return recognize_line(src, enabledIndexes);
}

TextLine CrnnNet::recognize_line(
        const cv::Mat& src,
        std::span<const std::size_t> candidates
) const
{
    if (src.empty() || src.type() != CV_8UC3) {
        throw ValueError("Recognition expects a non-empty BGR image.");
    }
    const float scale = static_cast<float>(dstHeight) / static_cast<float>(src.rows);
    const int dstWidth = (std::max)(1, static_cast<int>(static_cast<float>(src.cols) * scale));
    cv::Mat srcResize;
    cv::resize(src, srcResize, cv::Size(dstWidth, dstHeight));

    // Each synchronous Run borrows only its calling thread's scratch storage.
    thread_local std::vector<float> input;
    normalize_ocr_input(srcResize, meanValues, normValues, input);
    const std::array<std::int64_t, 4> shape{1, 3, dstHeight, dstWidth};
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
    if (info.GetElementType() != ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT ||
        dims.size() != 3 || dims[0] != 1 || dims[2] <= 0) {
        throw RuntimeError("Unexpected recognition output tensor.");
    }
    return decode_ctc_scores(
            {output.front().GetTensorData<float>(), info.GetElementCount()},
            static_cast<std::size_t>(dims[2]),
            keys,
            candidates
    );
}

std::vector<TextLine> CrnnNet::getTextLines(
        const std::vector<cv::Mat>& partImg
) const
{
    const auto size = partImg.size();
    std::vector<TextLine> textLines(size);
    for (std::size_t i = 0; i < size; ++i) {
        const double startCrnnTime = getCurrentTime();
        TextLine textLine = getTextLine(partImg[i]);
        textLine.time = getCurrentTime() - startCrnnTime;
        textLines[i] = std::move(textLine);
    }
    return textLines;
}

std::vector<TextLine> CrnnNet::getTextLines(
        const std::vector<cv::Mat>& partImg,
        const std::vector<std::string>& candidates
) const
{
    const auto size = partImg.size();
    std::vector<TextLine> textLines(size);
    std::vector<std::size_t> enabledIndexes;
    getTextIndexes(candidates, enabledIndexes);
    for (std::size_t i = 0; i < size; ++i) {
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
