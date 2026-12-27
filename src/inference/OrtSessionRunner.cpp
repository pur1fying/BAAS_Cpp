#include "inference/OrtSessionRunner.h"

#include <condition_variable>
#include <exception>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

#ifdef __DIRECTML__
#include <onnxruntime/core/providers/dml/dml_provider_factory.h>
#endif

#include "BAASExceptions.h"
#include "log/BAASModuleLogger.h"
#include "utils/BAASTextUtil.h"

BAAS_NAMESPACE_BEGIN

struct OrtShutdownRegistry {
    std::mutex mutex;
    std::condition_variable cv;
    std::uint64_t next_id = 0;
    std::vector<std::pair<std::uint64_t, std::function<void()>>> hooks;
    bool env_torn_down = false;
    std::uint64_t running_hook_id = 0;
    std::thread::id running_thread_id{};
};

namespace {

const auto kLog = baas_get_logger("inference.ort");

std::shared_ptr<OrtShutdownRegistry> shutdown_registry()
{
    static auto registry = std::make_shared<OrtShutdownRegistry>();
    return registry;
}

class OrtEnvHolder {
public:
    explicit OrtEnvHolder(int num_thread)
        : registry_(shutdown_registry())
    {
        Ort::ThreadingOptions options;
        const int requested = num_thread > 0 ? num_thread : 6;
        const int available = static_cast<int>(std::thread::hardware_concurrency());
        options.SetGlobalIntraOpNumThreads(
                available > 0 && available < requested ? available : requested
        );
        options.SetGlobalInterOpNumThreads(1);
        options.SetGlobalSpinControl(0);
        env_ = std::make_unique<Ort::Env>(options, ORT_LOGGING_LEVEL_ERROR, "BAAS");
    }

    ~OrtEnvHolder()
    {
        // Drain registered session owners (e.g. BAASOCR) before Ort::Env teardown.
        drain_ort_shutdown_registry(registry_);
        env_.reset();
    }

    OrtEnvHolder(const OrtEnvHolder&) = delete;
    OrtEnvHolder& operator=(const OrtEnvHolder&) = delete;

    [[nodiscard]] const Ort::Env& env() const noexcept
    {
        return *env_;
    }

private:
    std::shared_ptr<OrtShutdownRegistry> registry_;
    std::unique_ptr<Ort::Env> env_;
};

Ort::SessionOptions make_base_session_options(const OrtRunConfig& config)
{
    Ort::SessionOptions session_options;
    if (config.enable_cpu_memory_arena) {
        session_options.EnableCpuMemArena();
    } else {
        session_options.DisableCpuMemArena();
    }
    session_options.DisablePerSessionThreads();
    session_options.SetGraphOptimizationLevel(config.graph_opt_level);
    return session_options;
}

} // namespace

OrtShutdownHookGuard::OrtShutdownHookGuard(
        std::shared_ptr<OrtShutdownRegistry> registry,
        std::uint64_t id
) noexcept
    : registry_(std::move(registry)),
      id_(id)
{
}

OrtShutdownHookGuard::~OrtShutdownHookGuard() noexcept
{
    reset();
}

OrtShutdownHookGuard::OrtShutdownHookGuard(OrtShutdownHookGuard&& other) noexcept
    : registry_(std::move(other.registry_)),
      id_(std::exchange(other.id_, 0))
{
}

OrtShutdownHookGuard& OrtShutdownHookGuard::operator=(OrtShutdownHookGuard&& other) noexcept
{
    if (this != &other) {
        reset();
        registry_ = std::move(other.registry_);
        id_ = std::exchange(other.id_, 0);
    }
    return *this;
}

void OrtShutdownHookGuard::reset() noexcept
{
    if (registry_ != nullptr && id_ != 0) {
        try {
            std::unique_lock<std::mutex> lock(registry_->mutex);
            auto& hooks = registry_->hooks;
            bool removed = false;
            for (auto it = hooks.begin(); it != hooks.end(); ++it) {
                if (it->first == id_) {
                    hooks.erase(it);
                    removed = true;
                    break;
                }
            }
            if (!removed) {
                // Wait for any concurrent drain executing this hook on another thread.
                const std::thread::id self = std::this_thread::get_id();
                registry_->cv.wait(lock, [&]() {
                    return registry_->running_hook_id != id_ ||
                           registry_->running_thread_id == self;
                });
            }
        } catch (...) {
        }
    }
    registry_.reset();
    id_ = 0;
}

std::shared_ptr<OrtShutdownRegistry> create_ort_shutdown_registry()
{
    return std::make_shared<OrtShutdownRegistry>();
}

OrtShutdownHookGuard register_ort_shutdown_hook(
        const std::shared_ptr<OrtShutdownRegistry>& registry,
        std::function<void()> hook
)
{
    if (!registry || !hook) {
        return {};
    }
    std::uint64_t id = 0;
    {
        std::lock_guard<std::mutex> lock(registry->mutex);
        if (registry->env_torn_down) {
            return {};
        }
        id = ++registry->next_id;
        registry->hooks.emplace_back(id, std::move(hook));
    }
    return OrtShutdownHookGuard(registry, id);
}

void drain_ort_shutdown_registry(const std::shared_ptr<OrtShutdownRegistry>& registry) noexcept
{
    if (!registry) {
        return;
    }
    try {
        std::unique_lock<std::mutex> lock(registry->mutex);
        registry->env_torn_down = true;
        while (!registry->hooks.empty()) {
            const std::uint64_t id = registry->hooks.back().first;
            std::function<void()> fn = std::move(registry->hooks.back().second);
            registry->hooks.pop_back();
            registry->running_hook_id = id;
            registry->running_thread_id = std::this_thread::get_id();
            lock.unlock();

            if (fn) {
                try {
                    fn();
                } catch (...) {
                }
            }
            try {
                fn = nullptr;
            } catch (...) {
            }

            lock.lock();
            registry->running_hook_id = 0;
            registry->running_thread_id = std::thread::id{};
            registry->cv.notify_all();
        }
    } catch (...) {
    }
}

OrtShutdownHookGuard register_ort_shutdown_hook(std::function<void()> hook)
{
    return register_ort_shutdown_hook(shutdown_registry(), std::move(hook));
}

const Ort::Env& shared_ort_env(int num_thread)
{
    static const OrtEnvHolder holder(num_thread);
    return holder.env();
}

OrtSessionRunner::~OrtSessionRunner()
{
    reset();
}

void OrtSessionRunner::reset() noexcept
{
    session_.reset();
    model_path_.clear();
    input_names_.clear();
    output_names_.clear();
    input_names_ptr_.clear();
    output_names_ptr_.clear();
    using_cuda_ = false;
    degraded_to_cpu_ = false;
    degraded_reason_.clear();
}

void OrtSessionRunner::load_session(
        const std::filesystem::path& model_path,
        const OrtRunConfig& config
)
{
    if (model_path.empty() || !std::filesystem::exists(model_path)) {
        throw PathError("ONNX model file not found: " + BAASTextUtil::path_to_utf8(model_path));
    }

    reset();

    const Ort::Env& env = shared_ort_env(config.num_thread);
    std::unique_ptr<Ort::Session> session;
    bool using_cuda = false;
    bool degraded_to_cpu = false;
    std::string degraded_reason;

    if (config.gpu_id >= 0) {
#ifdef __CUDA__
        try {
            Ort::SessionOptions gpu_options = make_base_session_options(config);
            OrtCUDAProviderOptions cuda_options{};
            cuda_options.device_id = config.gpu_id;
            cuda_options.arena_extend_strategy = 0;
            cuda_options.gpu_mem_limit = config.cuda_mem_limit_bytes;
            cuda_options.cudnn_conv_algo_search = OrtCudnnConvAlgoSearchHeuristic;
            cuda_options.do_copy_in_default_stream = 1;
            gpu_options.AppendExecutionProvider_CUDA(cuda_options);
            session = std::make_unique<Ort::Session>(env, model_path.c_str(), gpu_options);
            using_cuda = true;
            if (!config.component_tag.empty()) {
                BAAS_LOG_INFO(
                        kLog,
                        "ort.provider_gpu",
                        "component",
                        config.component_tag,
                        "gpu_id",
                        config.gpu_id
                );
            }
        } catch (const std::exception& ex) {
            degraded_to_cpu = true;
            degraded_reason = ex.what();
            BAAS_LOG_WARN(
                    kLog,
                    "ort.cuda_fallback_cpu",
                    "component",
                    config.component_tag,
                    "gpu_id",
                    config.gpu_id,
                    "error",
                    degraded_reason
            );
        }
#elif defined(__DIRECTML__)
        try {
            Ort::SessionOptions gpu_options = make_base_session_options(config);
            OrtSessionOptionsAppendExecutionProvider_DML(gpu_options, config.gpu_id);
            session = std::make_unique<Ort::Session>(env, model_path.c_str(), gpu_options);
        } catch (const std::exception& ex) {
            degraded_to_cpu = true;
            degraded_reason = ex.what();
            BAAS_LOG_WARN(
                    kLog,
                    "ort.dml_fallback_cpu",
                    "component",
                    config.component_tag,
                    "gpu_id",
                    config.gpu_id,
                    "error",
                    degraded_reason
            );
        }
#else
        degraded_to_cpu = true;
        degraded_reason = "CUDA execution provider is unavailable in this build";
        if (!config.component_tag.empty()) {
            BAAS_LOG_WARN(
                    kLog,
                    "ort.gpu_unsupported",
                    "component",
                    config.component_tag,
                    "gpu_id",
                    config.gpu_id
            );
        }
#endif
    }

    if (!session) {
        Ort::SessionOptions cpu_options = make_base_session_options(config);
        if (!config.component_tag.empty()) {
            BAAS_LOG_INFO(kLog, "ort.provider_cpu", "component", config.component_tag);
        }
        session = std::make_unique<Ort::Session>(env, model_path.c_str(), cpu_options);
    }

    try {
        Ort::AllocatorWithDefaultOptions allocator;
        const std::size_t in_count = session->GetInputCount();
        std::vector<Ort::AllocatedStringPtr> in_ptrs;
        std::vector<const char*> in_names;
        in_ptrs.reserve(in_count);
        in_names.reserve(in_count);
        for (std::size_t i = 0; i < in_count; ++i) {
            in_ptrs.push_back(session->GetInputNameAllocated(i, allocator));
            in_names.push_back(in_ptrs.back().get());
        }

        const std::size_t out_count = session->GetOutputCount();
        std::vector<Ort::AllocatedStringPtr> out_ptrs;
        std::vector<const char*> out_names;
        out_ptrs.reserve(out_count);
        out_names.reserve(out_count);
        for (std::size_t i = 0; i < out_count; ++i) {
            out_ptrs.push_back(session->GetOutputNameAllocated(i, allocator));
            out_names.push_back(out_ptrs.back().get());
        }

        session_ = std::move(session);
        model_path_ = model_path;
        input_names_ptr_ = std::move(in_ptrs);
        input_names_ = std::move(in_names);
        output_names_ptr_ = std::move(out_ptrs);
        output_names_ = std::move(out_names);
        using_cuda_ = using_cuda;
        degraded_to_cpu_ = degraded_to_cpu;
        degraded_reason_ = std::move(degraded_reason);
    } catch (...) {
        reset();
        throw;
    }
}

bool OrtSessionRunner::is_loaded() const noexcept
{
    return session_ != nullptr;
}

bool OrtSessionRunner::using_cuda() const noexcept
{
    return using_cuda_;
}

bool OrtSessionRunner::degraded_to_cpu() const noexcept
{
    return degraded_to_cpu_;
}

const std::string& OrtSessionRunner::degraded_reason() const noexcept
{
    return degraded_reason_;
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

ONNXTensorElementDataType OrtSessionRunner::input_element_type(std::size_t index) const
{
    if (!session_) {
        throw RuntimeError("OrtSessionRunner::input_element_type called before load_session.");
    }
    if (index >= input_count()) {
        throw RuntimeError("OrtSessionRunner::input_element_type input index out of range.");
    }
    const Ort::TypeInfo type_info = session_->GetInputTypeInfo(index);
    if (type_info.GetONNXType() != ONNX_TYPE_TENSOR) {
        return ONNX_TENSOR_ELEMENT_DATA_TYPE_UNDEFINED;
    }
    return type_info.GetTensorTypeAndShapeInfo().GetElementType();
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
