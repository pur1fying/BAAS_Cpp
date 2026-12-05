#ifndef BAAS_CPP_OCR_ANGLENET_H_
#define BAAS_CPP_OCR_ANGLENET_H_

#include <filesystem>
#include <vector>

#include <opencv2/opencv.hpp>

#include "inference/OrtSessionRunner.h"
#include "ocr/OcrStruct.h"

BAAS_NAMESPACE_BEGIN

class AngleNet {
public:
    AngleNet();
    ~AngleNet() = default;

    void configure(
            const std::filesystem::path& model_path,
            int gpu_id = -1,
            int num_thread = 4,
            bool enable_cpu_memory_arena = false
    );

    void set_num_thread(int num_thread);

    void set_gpu_id(int gpu_id);

    void set_cpu_memory_arena(bool state);

    void initModel();

    void initModel(const std::filesystem::path& path);

    [[nodiscard]] std::vector<Angle> getAngles(
            const std::vector<cv::Mat>& partImgs,
            bool doAngle,
            bool mostAngle
    ) const;

    [[nodiscard]] const std::filesystem::path& getModelPath() const noexcept
    {
        return modelPath;
    }

private:
    [[nodiscard]] Angle getAngle(const cv::Mat& src) const;

    std::filesystem::path modelPath;
    OrtRunConfig run_config_;
    OrtSessionRunner runner_;

    const float meanValues[3] = {127.5f, 127.5f, 127.5f};
    const float normValues[3] = {1.0f / 127.5f, 1.0f / 127.5f, 1.0f / 127.5f};
    const int dstWidth = 192;
    const int dstHeight = 48;
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_OCR_ANGLENET_H_
