#ifndef BAAS_CPP_OCR_CRNNNET_H_
#define BAAS_CPP_OCR_CRNNNET_H_

#include <cstddef>
#include <filesystem>
#include <map>
#include <string>
#include <vector>

#include <opencv2/opencv.hpp>

#include "RuntimePaths.h"
#include "inference/OrtSessionRunner.h"
#include "ocr/OcrStruct.h"

BAAS_NAMESPACE_BEGIN

class CrnnNet {
public:
    CrnnNet();
    ~CrnnNet() = default;

    static inline std::string model_key_joined_path(
            const std::filesystem::path& model_path,
            const std::filesystem::path& keys_path
    )
    {
        return path_to_utf8(model_path) + " | " + path_to_utf8(keys_path);
    }

    void configure(
            const std::filesystem::path& model_path,
            const std::filesystem::path& keys_path,
            int gpu_id = -1,
            int num_thread = 4,
            bool enable_cpu_memory_arena = false
    );

    void set_num_thread(int num_thread);

    void set_gpu_id(int gpu_id);

    void set_cpu_memory_arena(bool state);

    void initModel();

    void initModel(
            const std::filesystem::path& pathStr,
            const std::filesystem::path& keysPath
    );

    [[nodiscard]] std::vector<TextLine> getTextLines(
            std::vector<cv::Mat>& partImg
    ) const;

    [[nodiscard]] std::vector<TextLine> getTextLines(
            std::vector<cv::Mat>& partImg,
            const std::vector<std::string>& candidates
    ) const;

    [[nodiscard]] TextLine getTextLine(const cv::Mat& src) const;

    [[nodiscard]] TextLine getTextLine(
            const cv::Mat& src,
            const std::vector<std::size_t>& enabledIndexes
    ) const;

    void getTextIndexes(
            const std::vector<std::string>& characters,
            std::vector<std::size_t>& enabledIndexes
    ) const;

    [[nodiscard]] std::string get_joined_path() const
    {
        return model_key_joined_path(modelPath, keyDictPath);
    }

private:
    [[nodiscard]] TextLine scoreToTextLine(
            const std::vector<float>& outputData,
            std::size_t h,
            std::size_t w
    ) const;

    [[nodiscard]] TextLine scoreToTextLine(
            const std::vector<float>& outputData,
            std::size_t h,
            std::size_t w,
            const std::vector<std::size_t>& enabledIndexes
    ) const;

    std::filesystem::path modelPath;
    std::filesystem::path keyDictPath;
    OrtRunConfig run_config_;
    OrtSessionRunner runner_;

    const float meanValues[3] = {127.5f, 127.5f, 127.5f};
    const float normValues[3] = {1.0f / 127.5f, 1.0f / 127.5f, 1.0f / 127.5f};
    const int dstHeight = 48;

    std::vector<std::string> keys;
    std::map<std::string, std::size_t> character2Index;
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_OCR_CRNNNET_H_
