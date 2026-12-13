#ifndef BAAS_CPP_OCR_DBNET_H_
#define BAAS_CPP_OCR_DBNET_H_

#include <atomic>
#include <filesystem>
#include <mutex>
#include <vector>

#include <opencv2/opencv.hpp>

#include "inference/OrtSessionRunner.h"
#include "ocr/OcrStruct.h"

BAAS_NAMESPACE_BEGIN

class DbNet {
public:
    DbNet();
    ~DbNet() = default;

    void configure(
            const std::filesystem::path& model_path,
            int gpu_id = -1,
            int num_thread = 4,
            bool enable_cpu_memory_arena = false
    );

    void set_num_thread(int num_thread);

    void set_gpu_id(int gpu_id);

    void set_cpu_memory_arena(bool state);

    void ensure_initialized() const;

    [[nodiscard]] bool is_initialized() const noexcept
    {
        return initialized_.load(std::memory_order_acquire);
    }

    void initModel();

    void initModel(const std::filesystem::path& path);

    [[nodiscard]] std::vector<TextBox> getTextBoxes(
            const cv::Mat& src,
            const ScaleParam& s,
            float boxScoreThresh,
            float boxThresh,
            float unClipRatio
    ) const;

    [[nodiscard]] const std::filesystem::path& getModelPath() const noexcept
    {
        return modelPath;
    }

private:
    std::filesystem::path modelPath;
    OrtRunConfig run_config_;
    mutable std::mutex init_mutex_;
    mutable std::atomic<bool> initialized_{false};
    mutable OrtSessionRunner runner_;

    const float meanValues[3] = {0.485f * 255.0f, 0.456f * 255.0f, 0.406f * 255.0f};
    const float normValues[3] = {1.0f / 0.229f / 255.0f, 1.0f / 0.224f / 255.0f, 1.0f / 0.225f / 255.0f};
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_OCR_DBNET_H_
