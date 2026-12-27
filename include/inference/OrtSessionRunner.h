#ifndef BAAS_CPP_INFERENCE_ORTSESSIONRUNNER_H_
#define BAAS_CPP_INFERENCE_ORTSESSIONRUNNER_H_

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include <onnxruntime/onnxruntime_cxx_api.h>

#include "core_defines.h"

BAAS_NAMESPACE_BEGIN

struct OrtRunConfig {
    int gpu_id = -1;
    int num_thread = 6;
    bool enable_cpu_memory_arena = true;
    std::size_t cuda_mem_limit_bytes = 2ULL * 1024 * 1024 * 1024;
    GraphOptimizationLevel graph_opt_level = GraphOptimizationLevel::ORT_ENABLE_ALL;
    std::string component_tag;
};

// The first caller fixes the intra-op budget for every session in this process.
const Ort::Env& shared_ort_env(int num_thread = 6);

struct OrtShutdownRegistry;

class OrtShutdownHookGuard {
public:
    OrtShutdownHookGuard() = default;
    ~OrtShutdownHookGuard() noexcept;

    OrtShutdownHookGuard(const OrtShutdownHookGuard&) = delete;
    OrtShutdownHookGuard& operator=(const OrtShutdownHookGuard&) = delete;

    OrtShutdownHookGuard(OrtShutdownHookGuard&& other) noexcept;
    OrtShutdownHookGuard& operator=(OrtShutdownHookGuard&& other) noexcept;

    void reset() noexcept;

private:
    friend OrtShutdownHookGuard register_ort_shutdown_hook(
            const std::shared_ptr<OrtShutdownRegistry>& registry,
            std::function<void()> hook
    );

    OrtShutdownHookGuard(std::shared_ptr<OrtShutdownRegistry> registry, std::uint64_t id) noexcept;

    std::shared_ptr<OrtShutdownRegistry> registry_;
    std::uint64_t id_ = 0;
};

[[nodiscard]] std::shared_ptr<OrtShutdownRegistry> create_ort_shutdown_registry();

[[nodiscard]] OrtShutdownHookGuard register_ort_shutdown_hook(
        const std::shared_ptr<OrtShutdownRegistry>& registry,
        std::function<void()> hook
);

void drain_ort_shutdown_registry(const std::shared_ptr<OrtShutdownRegistry>& registry) noexcept;

[[nodiscard]] OrtShutdownHookGuard register_ort_shutdown_hook(std::function<void()> hook);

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

    [[nodiscard]] bool using_cuda() const noexcept;

    [[nodiscard]] bool degraded_to_cpu() const noexcept;

    [[nodiscard]] const std::string& degraded_reason() const noexcept;

    [[nodiscard]] const std::filesystem::path& model_path() const noexcept;

    [[nodiscard]] std::size_t input_count() const noexcept;

    [[nodiscard]] std::size_t output_count() const noexcept;

    [[nodiscard]] std::vector<std::int64_t> input_shape(std::size_t index = 0) const;

    [[nodiscard]] ONNXTensorElementDataType input_element_type(std::size_t index = 0) const;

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
    bool using_cuda_ = false;
    bool degraded_to_cpu_ = false;
    std::string degraded_reason_;
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_INFERENCE_ORTSESSIONRUNNER_H_
