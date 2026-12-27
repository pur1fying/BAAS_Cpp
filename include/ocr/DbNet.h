#ifndef BAAS_CPP_OCR_DBNET_H_
#define BAAS_CPP_OCR_DBNET_H_

#include <array>
#include <atomic>
#include <filesystem>
#include <mutex>
#include <string>
#include <vector>

#include <opencv2/opencv.hpp>

#include "RuntimePaths.h"
#include "inference/OrtSessionRunner.h"
#include "ocr/OcrStruct.h"
#include "ocr/SharedModelCache.h"

BAAS_NAMESPACE_BEGIN

[[nodiscard]] cv::Mat db_probability_mask(
        const cv::Mat& probabilities,
        float threshold
);

class DbNet {
public:
    DbNet();
    ~DbNet() = default;

    static inline std::string model_cache_key(
            const std::filesystem::path& model_path,
            int gpu_id,
            int num_thread,
            bool enable_cpu_memory_arena
    )
    {
        return make_ort_model_cache_key(
                path_to_utf8(model_path),
                gpu_id,
                num_thread,
                enable_cpu_memory_arena
        );
    }

    void configure(
            const std::filesystem::path& model_path,
            int gpu_id = -1,
            int num_thread = 6,
            bool enable_cpu_memory_arena = true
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

    [[nodiscard]] std::string cache_key() const
    {
        std::lock_guard<std::mutex> lock(init_mutex_);
        return model_cache_key(
                modelPath,
                run_config_.gpu_id,
                run_config_.num_thread,
                run_config_.enable_cpu_memory_arena
        );
    }

    [[nodiscard]] bool using_cuda() const noexcept
    {
        std::lock_guard<std::mutex> lock(init_mutex_);
        return runner_.using_cuda();
    }

    [[nodiscard]] bool degraded_to_cpu() const noexcept
    {
        std::lock_guard<std::mutex> lock(init_mutex_);
        return runner_.degraded_to_cpu();
    }

    [[nodiscard]] std::string degraded_reason() const
    {
        std::lock_guard<std::mutex> lock(init_mutex_);
        return runner_.degraded_reason();
    }

private:
    std::filesystem::path modelPath;
    OrtRunConfig run_config_;
    mutable std::mutex init_mutex_;
    mutable std::atomic<bool> initialized_{false};
    mutable OrtSessionRunner runner_;

    const std::array<float, 3> meanValues = {0.485f * 255.0f, 0.456f * 255.0f, 0.406f * 255.0f};
    const std::array<float, 3> normValues = {1.0f / 0.229f / 255.0f, 1.0f / 0.224f / 255.0f, 1.0f / 0.225f / 255.0f};
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_OCR_DBNET_H_
