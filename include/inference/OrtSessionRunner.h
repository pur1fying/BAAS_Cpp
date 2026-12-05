#ifndef BAAS_CPP_INFERENCE_ORTSESSIONRUNNER_H_
#define BAAS_CPP_INFERENCE_ORTSESSIONRUNNER_H_

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

#include <onnxruntime/onnxruntime_cxx_api.h>

#include "core_defines.h"

BAAS_NAMESPACE_BEGIN

struct OrtRunConfig {
    int gpu_id = -1;
    int num_thread = 4;
    bool enable_cpu_memory_arena = false;
    std::size_t cuda_mem_limit_bytes = 2ULL * 1024 * 1024 * 1024;
    GraphOptimizationLevel graph_opt_level = GraphOptimizationLevel::ORT_ENABLE_ALL;
    std::string component_tag;
};

const Ort::Env& shared_ort_env();

class OrtSessionRunner {
public:
    OrtSessionRunner() = default;
    ~OrtSessionRunner();

    OrtSessionRunner(const OrtSessionRunner&) = delete;
    OrtSessionRunner& operator=(const OrtSessionRunner&) = delete;

    OrtSessionRunner(OrtSessionRunner&&) noexcept = default;
    OrtSessionRunner& operator=(OrtSessionRunner&&) noexcept = default;

    void load_session(
            const std::filesystem::path& model_path,
            const OrtRunConfig& config
    );

    void reset() noexcept;

    [[nodiscard]] bool is_loaded() const noexcept;

    [[nodiscard]] const std::filesystem::path& model_path() const noexcept;

    [[nodiscard]] std::size_t input_count() const noexcept;

    [[nodiscard]] std::size_t output_count() const noexcept;

    [[nodiscard]] std::vector<std::int64_t> input_shape(std::size_t index = 0) const;

    [[nodiscard]] std::vector<std::int64_t> output_shape(std::size_t index = 0) const;

    [[nodiscard]] std::vector<Ort::Value> run(
            const Ort::Value* input_tensors,
            std::size_t input_tensor_count = 1
    ) const;

private:
    std::filesystem::path model_path_;
    mutable std::unique_ptr<Ort::Session> session_;
    std::vector<Ort::AllocatedStringPtr> input_names_ptr_;
    std::vector<Ort::AllocatedStringPtr> output_names_ptr_;
    std::vector<const char*> input_names_;
    std::vector<const char*> output_names_;
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_INFERENCE_ORTSESSIONRUNNER_H_
