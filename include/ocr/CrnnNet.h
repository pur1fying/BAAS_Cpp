#ifndef BAAS_CPP_OCR_CRNNNET_H_
#define BAAS_CPP_OCR_CRNNNET_H_

#include <array>
#include <cstddef>
#include <filesystem>
#include <map>
#include <span>
#include <string>
#include <vector>

#include <opencv2/opencv.hpp>

#include "RuntimePaths.h"
#include "inference/OrtSessionRunner.h"
#include "ocr/OcrStruct.h"
#include "ocr/SharedModelCache.h"

BAAS_NAMESPACE_BEGIN

[[nodiscard]] TextLine decode_ctc_scores(
        std::span<const float> scores,
        std::size_t class_count,
        const std::vector<std::string>& keys,
        std::span<const std::size_t> candidates
);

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

    static inline std::string model_cache_key(
            const std::filesystem::path& model_path,
            const std::filesystem::path& keys_path,
            int gpu_id,
            int num_thread,
            bool enable_cpu_memory_arena
    )
    {
        return make_ort_model_cache_key(
                model_key_joined_path(model_path, keys_path),
                gpu_id,
                num_thread,
                enable_cpu_memory_arena
        );
    }

    void configure(
            const std::filesystem::path& model_path,
            const std::filesystem::path& keys_path,
            int gpu_id = -1,
            int num_thread = 6,
            bool enable_cpu_memory_arena = true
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
            const std::vector<cv::Mat>& partImg
    ) const;

    [[nodiscard]] std::vector<TextLine> getTextLines(
            const std::vector<cv::Mat>& partImg,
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

    [[nodiscard]] std::string cache_key() const
    {
        return model_cache_key(
                modelPath,
                keyDictPath,
                run_config_.gpu_id,
                run_config_.num_thread,
                run_config_.enable_cpu_memory_arena
        );
    }

    [[nodiscard]] bool using_cuda() const noexcept
    {
        return runner_.using_cuda();
    }

    [[nodiscard]] bool degraded_to_cpu() const noexcept
    {
        return runner_.degraded_to_cpu();
    }

    [[nodiscard]] const std::string& degraded_reason() const noexcept
    {
        return runner_.degraded_reason();
    }

private:
    [[nodiscard]] TextLine recognize_line(
            const cv::Mat& src,
            std::span<const std::size_t> candidates
    ) const;

    std::filesystem::path modelPath;
    std::filesystem::path keyDictPath;
    OrtRunConfig run_config_;
    OrtSessionRunner runner_;

    const std::array<float, 3> meanValues = {127.5f, 127.5f, 127.5f};
    const std::array<float, 3> normValues = {1.0f / 127.5f, 1.0f / 127.5f, 1.0f / 127.5f};
    const int dstHeight = 48;

    std::vector<std::string> keys;
    std::map<std::string, std::size_t> character2Index;
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_OCR_CRNNNET_H_
