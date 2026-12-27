#include "inference/OrtSessionRunner.h"

#include <utility>

#ifdef __DIRECTML__
#include <onnxruntime/core/providers/dml/dml_provider_factory.h>
#endif

#include "BAASExceptions.h"
#include "log/BAASModuleLogger.h"

BAAS_NAMESPACE_BEGIN

namespace {

const auto kLog = baas_get_logger("inference.ort");

} // namespace

const Ort::Env& shared_ort_env()
{
    static const Ort::Env env(ORT_LOGGING_LEVEL_ERROR, "BAAS");
    return env;
}

OrtSessionRunner::~OrtSessionRunner()
{
    reset();
}

void OrtSessionRunner::reset() noexcept
{
    session_.reset();
    input_names_.clear();
    output_names_.clear();
    input_names_ptr_.clear();
    output_names_ptr_.clear();
}

void OrtSessionRunner::load_session(
        const std::filesystem::path& model_path,
        const OrtRunConfig& config
)
{
    if (model_path.empty() || !std::filesystem::exists(model_path)) {
        throw PathError("ONNX model file not found: " + model_path.string());
    }

    Ort::SessionOptions session_options;
#ifdef __CUDA__
    if (config.gpu_id >= 0) {
        OrtCUDAProviderOptions cuda_options{};
        cuda_options.device_id = config.gpu_id;
        cuda_options.arena_extend_strategy = 0;
        cuda_options.gpu_mem_limit = config.cuda_mem_limit_bytes;
        cuda_options.cudnn_conv_algo_search = OrtCudnnConvAlgoSearchDefault;
        cuda_options.do_copy_in_default_stream = 1;
        session_options.AppendExecutionProvider_CUDA(cuda_options);
        if (!config.component_tag.empty()) {
            BAAS_LOG_INFO(kLog, "ort.provider_gpu", "component", config.component_tag, "gpu_id", config.gpu_id);
        }
    } else if (!config.component_tag.empty()) {
        BAAS_LOG_INFO(kLog, "ort.provider_cpu", "component", config.component_tag);
    }
#else
    if (config.gpu_id >= 0 && !config.component_tag.empty()) {
        BAAS_LOG_WARN(kLog, "ort.gpu_unsupported", "component", config.component_tag, "gpu_id", config.gpu_id);
    }
    if (!config.component_tag.empty()) {
        BAAS_LOG_INFO(kLog, "ort.provider_cpu", "component", config.component_tag);
    }
#endif

#ifdef __DIRECTML__
    if (config.gpu_id >= 0) {
        OrtSessionOptionsAppendExecutionProvider_DML(session_options, config.gpu_id);
    }
#endif

    if (config.enable_cpu_memory_arena) {
        session_options.EnableCpuMemArena();
    } else {
        session_options.DisableCpuMemArena();
    }

    session_options.SetInterOpNumThreads(config.num_thread);
    session_options.SetIntraOpNumThreads(config.num_thread);
    session_options.SetGraphOptimizationLevel(config.graph_opt_level);

    reset();

#ifdef _WIN32
    const std::wstring wide_path = model_path.wstring();
    session_ = std::make_unique<Ort::Session>(shared_ort_env(), wide_path.c_str(), session_options);
#else
    session_ = std::make_unique<Ort::Session>(shared_ort_env(), model_path.c_str(), session_options);
#endif
    model_path_ = model_path;

    Ort::AllocatorWithDefaultOptions allocator;
    const std::size_t in_count = session_->GetInputCount();
    input_names_ptr_.reserve(in_count);
    input_names_.reserve(in_count);
    for (std::size_t i = 0; i < in_count; ++i) {
        input_names_ptr_.push_back(session_->GetInputNameAllocated(i, allocator));
        input_names_.push_back(input_names_ptr_.back().get());
    }

    const std::size_t out_count = session_->GetOutputCount();
    output_names_ptr_.reserve(out_count);
    output_names_.reserve(out_count);
    for (std::size_t i = 0; i < out_count; ++i) {
        output_names_ptr_.push_back(session_->GetOutputNameAllocated(i, allocator));
        output_names_.push_back(output_names_ptr_.back().get());
    }
}

bool OrtSessionRunner::is_loaded() const noexcept
{
    return session_ != nullptr;
}

const std::filesystem::path& OrtSessionRunner::model_path() const noexcept
{
    return model_path_;
}

std::size_t OrtSessionRunner::input_count() const noexcept
{
    return input_names_.size();
}

std::size_t OrtSessionRunner::output_count() const noexcept
{
    return output_names_.size();
}

std::vector<std::int64_t> OrtSessionRunner::input_shape(std::size_t index) const
{
    if (!session_) {
        throw RuntimeError("OrtSessionRunner::input_shape called before load_session.");
    }
    if (index >= input_names_.size()) {
        throw ValueError("OrtSessionRunner input index out of range.");
    }
    return session_->GetInputTypeInfo(index).GetTensorTypeAndShapeInfo().GetShape();
}

std::vector<std::int64_t> OrtSessionRunner::output_shape(std::size_t index) const
{
    if (!session_) {
        throw RuntimeError("OrtSessionRunner::output_shape called before load_session.");
    }
    if (index >= output_names_.size()) {
        throw ValueError("OrtSessionRunner output index out of range.");
    }
    return session_->GetOutputTypeInfo(index).GetTensorTypeAndShapeInfo().GetShape();
}

std::vector<Ort::Value> OrtSessionRunner::run(
        const Ort::Value* input_tensors,
        std::size_t input_tensor_count
) const
{
    if (!session_) {
        throw RuntimeError("OrtSessionRunner::run called before load_session.");
    }
    if (input_tensors == nullptr && input_tensor_count > 0) {
        throw ValueError("OrtSessionRunner::run received null input_tensors.");
    }
    if (input_tensor_count != input_names_.size()) {
        throw ValueError("OrtSessionRunner::run input tensor count mismatch.");
    }
    return session_->Run(
            Ort::RunOptions{nullptr},
            input_names_.data(),
            input_tensors,
            input_tensor_count,
            output_names_.data(),
            output_names_.size()
    );
}

BAAS_NAMESPACE_END
