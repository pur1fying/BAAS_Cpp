#include "ocr_server/OcrServer.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#else
#include <unistd.h>
#endif

#include <onnxruntime/onnxruntime_c_api.h>
#include <opencv2/core/mat.hpp>
#include <opencv2/imgcodecs.hpp>

#ifndef __ANDROID__
#include "BAASExternalIPC.h"
#endif
#include "BAASGlobals.h"
#include "BAAS_version.h"
#include "config/BAASStaticConfig.h"
#include "log/BAASModuleLogger.h"
#include "ocr/BAASOCR.h"
#include "ocr/OcrUtils.h"
#include "utils/BAASImageUtil.h"

BAAS_NAMESPACE_BEGIN

namespace {

using Json = nlohmann::json;
using Clock = std::chrono::steady_clock;

const auto kLog = baas_get_logger("ocr.server");

constexpr int max_image_bytes = 32 * 1024 * 1024;

class ActiveInferenceCounterGuard {
public:
    explicit ActiveInferenceCounterGuard(std::atomic<std::size_t>& counter) noexcept
        : counter_(counter)
    {
        counter_.fetch_add(1, std::memory_order_acq_rel);
    }

    ~ActiveInferenceCounterGuard() noexcept
    {
        counter_.fetch_sub(1, std::memory_order_acq_rel);
    }

    ActiveInferenceCounterGuard(const ActiveInferenceCounterGuard&) = delete;
    ActiveInferenceCounterGuard& operator=(const ActiveInferenceCounterGuard&) = delete;

private:
    std::atomic<std::size_t>& counter_;
};

bool is_inference_route(const std::string& path) noexcept
{
    return path == "/ocr" || path == "/ocr_for_single_line" || path == "/get_text_boxes";
}

int checked_number(const Json& value, int minimum, int maximum)
{
    if (!value.is_number_integer() || (value.is_number_unsigned() && value.get<std::uint64_t>() >
        static_cast<std::uint64_t>(maximum))) {
        throw std::invalid_argument("Invalid integer");
    }
    const auto number = value.get<std::int64_t>();
    if (number < minimum || number > maximum) {
        throw std::invalid_argument("Out of range");
    }
    return static_cast<int>(number);
}

int option(const Json& body, const std::string& key, int fallback, int minimum, int maximum)
{
    return body.contains(key) ? checked_number(body.at(key), minimum, maximum) : fallback;
}

int resolve_request_priority(const httplib::Request& request, const Json& body)
{
    if (body.contains("pri")) {
        const auto& pri_val = body.at("pri");
        if (!pri_val.is_number_integer()) {
            throw std::invalid_argument("Invalid priority");
        }
        if (pri_val.is_number_unsigned()) {
            const auto value = pri_val.get<std::uint64_t>();
            if (value > static_cast<std::uint64_t>(OcrPriorityScheduler::kMaxPriority)) {
                return OcrPriorityScheduler::kMaxPriority;
            }
            return static_cast<int>(value);
        }
        const auto value = pri_val.get<std::int64_t>();
        if (value < OcrPriorityScheduler::kMinPriority) {
            return OcrPriorityScheduler::kMinPriority;
        }
        if (value > OcrPriorityScheduler::kMaxPriority) {
            return OcrPriorityScheduler::kMaxPriority;
        }
        return static_cast<int>(value);
    }
    if (request.get_header_value("X-BAAS-Priority") == "high") {
        return OcrPriorityScheduler::kDefaultHighPriority;
    }
    return OcrPriorityScheduler::kDefaultPriority;
}

void reply(httplib::Response& response, int status, const Json& body)
{
    response.status = status;
    response.set_content(body.dump(), "application/json");
}

cv::Mat decode_upload(const httplib::Request& request)
{
    const auto file = request.get_file_value("image");
    const auto& bytes = file.content;
    if (bytes.size() < 24 || bytes.compare(0, 8, "\x89PNG\r\n\x1a\n", 8) != 0 ||
        bytes.compare(12, 4, "IHDR") != 0) {
        throw std::invalid_argument("Expected PNG");
    }
    const auto dimension = [&](std::size_t offset) {
        std::uint32_t value = 0;
        for (std::size_t i = 0; i < 4; ++i) {
            value = (value << 8) | static_cast<unsigned char>(bytes[offset + i]);
        }
        return value;
    };
    const auto width = dimension(16);
    const auto height = dimension(20);
    if (!width || !height || width > 16384 || height > 16384 ||
        static_cast<std::uint64_t>(width) * static_cast<std::uint64_t>(height) >
                static_cast<std::uint64_t>(max_image_bytes / 3)) {
        throw std::invalid_argument("Invalid PNG size");
    }
    return cv::imdecode(std::vector<unsigned char>(bytes.begin(), bytes.end()), cv::IMREAD_COLOR);
}

} // namespace

struct OcrServer::Mapping {
#ifndef __ANDROID__
    Mapping(const std::string& name, std::size_t bytes, std::string owner, int pid)
        : block(name, bytes, nullptr, true),
          capacity(bytes),
          client(std::move(owner)),
          client_pid(pid)
    {
        if (pid > 0) {
#ifdef _WIN32
            process.reset(OpenProcess(SYNCHRONIZE, FALSE, static_cast<DWORD>(pid)));
            if (!process) {
                block.safe_release();
                throw std::invalid_argument("Invalid client process");
            }
#else
            process = pid;
#endif
        }
    }

    [[nodiscard]] bool expired() const
    {
#ifdef _WIN32
        return process && WaitForSingleObject(process.get(), 0) != WAIT_TIMEOUT;
#else
        return process > 0 && kill(process, 0) != 0 && errno == ESRCH;
#endif
    }

    [[nodiscard]] bool same_owner(const std::string& owner, int pid) const noexcept
    {
        if (client != owner) {
            return false;
        }
        if (!owner.empty() && client_pid != pid) {
            return false;
        }
        return true;
    }

#ifdef _WIN32
    std::unique_ptr<void, decltype(&CloseHandle)> process{nullptr, CloseHandle};
#else
    int process = 0;
#endif

    ~Mapping()
    {
        block.safe_release();
    }

    shm_core block;
    std::size_t capacity;
    std::string client;
    int client_pid = 0;
#endif
};

OcrServer::OcrServer(OcrServerConfig config)
    : config_(std::move(config)),
      scheduler_(
              config_.max_queue,
              std::chrono::milliseconds(500),
              config_.max_high_concurrency,
              config_.max_low_concurrency
      )
{
    if (config_.host == "localhost") {
        config_.host = "127.0.0.1";
    } else if (config_.host == "[::1]") {
        config_.host = "::1";
    }
    if (config_.host != "127.0.0.1" && config_.host != "::1") {
        throw std::invalid_argument("OCR requires a loopback host");
    }
    server_.set_payload_max_length(max_image_bytes);
    server_.set_read_timeout(3, 0);
    server_.set_write_timeout(3, 0);
    server_.set_keep_alive_timeout(2);
    const std::size_t http_threads =
            config_.max_queue + config_.max_high_concurrency + config_.max_low_concurrency + 8;
    const std::size_t http_queue = config_.max_queue + 8;
    server_.new_task_queue = [http_threads, http_queue]() {
        return std::make_unique<httplib::ThreadPool>(http_threads, http_queue).release();
    };
    register_routes();
}

OcrServer::~OcrServer()
{
    stop();
}

int OcrServer::start()
{
    if (listener_.joinable()) {
        throw std::logic_error("OCR already running");
    }
    init_path(config_.project_dir);
    initialized_ = true;
    static_config = BAASStaticConfig::getStaticConfig();
    BAASOCR::shared().update_valid_languages();
    if (config_.port == 0) {
        config_.port = server_.bind_to_any_port(config_.host);
    } else if (!server_.bind_to_port(config_.host, config_.port)) {
        throw std::runtime_error("OCR bind failed");
    }
    if (config_.port <= 0) {
        throw std::runtime_error("No available OCR port");
    }
    listener_ = std::thread([this]() {
        try {
            failed_ = !server_.listen_after_bind();
        } catch (...) {
            failed_ = true;
        }
        server_.decommission();
    });
    server_.wait_until_ready();
    if (!running()) {
        throw std::runtime_error("OCR listener failed");
    }
    return config_.port;
}

void OcrServer::stop()
{
    if (listener_.joinable()) {
        scheduler_.stop();
        server_.stop();
        listener_.join();
    }
    if (initialized_) {
        initialized_ = false;
        {
            std::lock_guard<std::mutex> lock(mappings_mutex_);
            mappings_.clear();
        }
        BAASOCR::shared().shutdown();
        BAASStaticConfig::reset();
        std::lock_guard<std::mutex> lock(status_mutex_);
        loaded_.clear();
        active_gpu_ = -1;
    }
}

bool OcrServer::running() const
{
    return !failed_ && server_.is_running();
}

Json OcrServer::health() const
{
    const auto state = scheduler_.status();
    std::string degraded_reason;
    const bool degraded = BAASOCR::shared().any_degraded_to_cpu(degraded_reason);
    std::lock_guard<std::mutex> lock(status_mutex_);
    Json capabilities = {"ocr.serve.v1", "ocr.http.v1", "ocr.health.v1", "ocr.priority.v1"};
#ifndef __ANDROID__
    capabilities.push_back("ocr.shm.v1");
#endif
    if (!config_.token.empty()) {
        capabilities.push_back("ocr.auth_token.v1");
    }
#ifdef _WIN32
    const auto pid = GetCurrentProcessId();
#else
    const auto pid = getpid();
#endif
    return {
        {"pid", pid},
        {"instance_id", config_.instance_id},
        {"generation", config_.generation},
        {"status", "ok"},
        {"protocol_version", 1},
        {"version", BAAS_VERSION},
        {"commit", GIT_HASH},
        {"ort_version", OrtGetApiBase()->GetVersionString()},
        {"capabilities", capabilities},
        {"loaded_languages", loaded_},
        {"active_requests", state.active_count},
        {"queue_depth", {{"high", state.high}, {"normal", state.normal}}},
        {"provider", (active_gpu_ < 0 || degraded) ? "cpu" : "cuda"},
        {"degraded_from", degraded ? Json("cuda") : Json(nullptr)},
        {"degraded_reason", degraded ? Json(degraded_reason) : Json(nullptr)}
    };
}

void OcrServer::register_routes()
{
    const auto route = [this](const httplib::Request& request, httplib::Response& response) {
        handle(request, response);
    };
    server_.Get("/health", route);
    server_.Get("/release_all", route);
    for (const auto& path : {"/init_model", "/release_model", "/create_shared_memory",
                             "/release_shared_memory", "/ocr", "/ocr_for_single_line",
                             "/get_text_boxes", "/enable_thread_pool", "/disable_thread_pool", "/test"}) {
        server_.Post(path, route);
    }
}

bool OcrServer::has_active_client_leases()
{
#ifndef __ANDROID__
    std::lock_guard<std::mutex> lock(mappings_mutex_);
    std::erase_if(mappings_, [](const auto& entry) { return entry.second->expired(); });
    return std::any_of(mappings_.begin(), mappings_.end(), [](const auto& entry) {
        return !entry.second->client.empty();
    });
#else
    return false;
#endif
}

void OcrServer::handle(const httplib::Request& request, httplib::Response& response)
{
    try {
        if (!local_http_request(request, config_.port)) {
            reply(response, 403, {{"error_code", "FORBIDDEN"}});
            return;
        }
        const bool authenticated = authenticated_request(request, config_.token);
        if (request.path == "/health") {
            reply(response, 200, authenticated ? health() : Json{{"status", "ok"}});
            return;
        }
        if (!authenticated) {
            reply(response, 401, {{"error_code", "AUTH_REQUIRED"}});
            return;
        }

        if (is_inference_route(request.path)) {
            const auto body = Json::parse(
                    request.has_file("data") ? request.get_file_value("data").content : request.body
            );
            if (!body.is_object()) {
                throw std::invalid_argument("Expected JSON object");
            }
            const int priority = resolve_request_priority(request, body);
            ActiveInferenceCounterGuard counter_guard(active_inferences_);
            if (!scheduler_.run_with_priority(priority, [&]() {
                    handle_inference(request, body, response);
                })) {
                reply(response, 503, {{"error_code", "OCR_QUEUE_OVERLOADED"}, {"retry_after_ms", 100}});
            }
            return;
        }

        handle_control(request, response);
    } catch (const std::exception&) {
        reply(response, 400, {{"error_code", "INVALID_OCR_REQUEST"}});
    } catch (...) {
        reply(response, 500, {{"error_code", "OCR_FAILURE"}});
    }
}

void OcrServer::handle_control(const httplib::Request& request, httplib::Response& response)
{
    const auto start = Clock::now();
    const auto elapsed = [&]() {
        return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count();
    };
    auto& engine = BAASOCR::shared();
    const auto& route = request.path;
    const auto owner = request.get_header_value("X-BAAS-Client");

    if (route == "/test") {
        response.set_content("Request received", "text/plain");
        return;
    }

    if (route == "/enable_thread_pool" || route == "/disable_thread_pool") {
        if (has_active_client_leases()) {
            reply(response, 409, {{"error_code", "OCR_IN_USE"}});
            return;
        }
        if (!owner.empty()) {
            reply(response, 403, {{"error_code", "OWNER_REQUIRED"}});
            return;
        }
        if (route == "/enable_thread_pool") {
            (void)checked_number(Json::parse(request.body).at("thread_count"), 1, 32);
        }
        // BAASOCR shares the global ORT worker pool; legacy thread-pool routes are compatible no-ops.
        BAAS_LOG_INFO(kLog, "ocr_server.thread_pool_noop", "route", route);
        response.set_content("Success.", "text/plain");
        return;
    }

    if (route == "/release_all") {
        std::lock_guard<std::mutex> model_lock(model_mutex_);
        std::unique_lock<std::shared_mutex> release_guard(inference_mutex_, std::try_to_lock);
        if (!release_guard.owns_lock() ||
            active_inferences_.load(std::memory_order_acquire) > 0 ||
            has_active_client_leases()) {
            reply(response, 409, {{"error_code", "OCR_IN_USE"}});
            return;
        }
        if (!owner.empty()) {
            reply(response, 403, {{"error_code", "OWNER_REQUIRED"}});
            return;
        }
        engine.release_all();
        {
            std::lock_guard<std::mutex> status_lock(status_mutex_);
            loaded_.clear();
            active_gpu_ = -1;
        }
        response.set_content(std::to_string(elapsed()), "text/plain");
        return;
    }

    const auto body = Json::parse(request.body);
    if (!body.is_object()) {
        throw std::invalid_argument("Expected JSON object");
    }

    if (route == "/init_model" || route == "/release_model") {
        const auto languages = body.at("language").get<std::vector<std::string>>();
        if (languages.empty() || languages.size() > 32) {
            throw std::invalid_argument("Invalid language list");
        }
        std::lock_guard<std::mutex> model_lock(model_mutex_);
        std::unique_lock<std::shared_mutex> release_guard;
        if (route == "/release_model") {
            release_guard = std::unique_lock<std::shared_mutex>(inference_mutex_, std::try_to_lock);
            if (!release_guard.owns_lock() ||
                active_inferences_.load(std::memory_order_acquire) > 0 ||
                has_active_client_leases()) {
                reply(response, 409, {{"error_code", "OCR_IN_USE"}});
                return;
            }
            if (!owner.empty()) {
                reply(response, 403, {{"error_code", "OWNER_REQUIRED"}});
                return;
            }
        }

        int current_gpu = -1;
        bool has_loaded = false;
        {
            std::lock_guard<std::mutex> status_lock(status_mutex_);
            current_gpu = active_gpu_;
            has_loaded = !loaded_.empty();
        }

        Json result;
        int effective_gpu = current_gpu;
        if (route == "/init_model") {
            std::optional<int> requested_gpu;
            if (body.contains("gpu_id")) {
                requested_gpu = checked_number(body.at("gpu_id"), -1, 65535);
            }
            std::optional<int> requested_threads;
            if (body.contains("num_thread")) {
                requested_threads = checked_number(body.at("num_thread"), 1, 64);
            }
            std::optional<bool> requested_arena;
            if (body.contains("EnableCpuMemoryArena")) {
                requested_arena = body.at("EnableCpuMemoryArena").get<bool>();
            }

            // Precedence: explicit request field -> active loaded GPU / loaded settings file -> g2 defaults.
            if (requested_gpu.has_value()) {
                effective_gpu = *requested_gpu;
            } else if (!has_loaded) {
                effective_gpu = engine.resolved_init_defaults().gpu_id;
            }
            if (has_loaded && effective_gpu != current_gpu) {
                reply(response, 409, {{"error_code", "OCR_PROVIDER_CONFLICT"}});
                return;
            }
#ifndef __CUDA__
            if (effective_gpu != -1) {
                throw std::invalid_argument("GPU unavailable");
            }
#endif
            result = engine.init(languages, effective_gpu, requested_threads, requested_arena);
        } else {
            result = engine.release(languages);
        }

        {
            std::lock_guard<std::mutex> status_lock(status_mutex_);
            for (const auto& lang : languages) {
                if (engine.language_inited(lang)) {
                    loaded_.insert(lang);
                } else {
                    loaded_.erase(lang);
                }
            }
            active_gpu_ = loaded_.empty() ? -1 : effective_gpu;
        }
        reply(response, 200, {{"ret", result}, {"time", elapsed()}});
        return;
    }

#ifndef __ANDROID__
    if (route == "/create_shared_memory" || route == "/release_shared_memory") {
        const auto name = body.value("shared_memory_name", body.value("name", ""));
        if (name.empty() || name == "/" || name.size() > 128 || body.value("name", name) != name ||
            name.find('\0') != std::string::npos || name.find('\\') != std::string::npos ||
            name.find('/', name.front() == '/' ? 1 : 0) != std::string::npos) {
            throw std::invalid_argument("Invalid mapping name");
        }
        std::lock_guard<std::mutex> lock(mappings_mutex_);
        std::erase_if(mappings_, [](const auto& entry) { return entry.second->expired(); });
        if (route == "/create_shared_memory") {
            const auto bytes = static_cast<std::size_t>(checked_number(body.at("size"), 1, max_image_bytes));
            const int pid = owner.empty() ? 0 : checked_number(body.at("client_pid"), 1, 2147483647);
            auto it = mappings_.find(name);
            if (it != mappings_.end()) {
                if (!it->second->same_owner(owner, pid)) {
                    throw std::invalid_argument("Mapping owner mismatch");
                }
                if (bytes <= it->second->capacity) {
                    // Idempotent reuse for the same client/PID when capacity is already sufficient.
                    response.set_content("Success.", "text/plain");
                    return;
                }
                // Safe resize: refuse if any in-flight inference holds an active RAII pin.
                if (it->second.use_count() > 1) {
                    reply(response, 409, {{"error_code", "OCR_IN_USE"}});
                    return;
                }
                const std::size_t old_capacity = it->second->capacity;
                it->second->block.safe_release();
                try {
                    shm_core replacement(name, bytes, nullptr, true);
                    it->second->block = std::move(replacement);
                    it->second->capacity = bytes;
                } catch (const Shared_Memory_Error&) {
#ifdef _WIN32
                    // On Windows, a client still holding an open handle keeps the named section alive.
                    // Re-attach so the valid existing slot is preserved instead of permanently lost.
                    try {
                        shm_core restored(name, 0, nullptr, false);
                        it->second->block = std::move(restored);
                        it->second->capacity = (std::min)(old_capacity, it->second->block.size);
                    } catch (const Shared_Memory_Error&) {
                        try {
                            shm_core retry(name, bytes, nullptr, true);
                            it->second->block = std::move(retry);
                            it->second->capacity = bytes;
                            response.set_content("Success.", "text/plain");
                            return;
                        } catch (const Shared_Memory_Error&) {
                            mappings_.erase(it);
                        }
                    }
#else
                    (void)old_capacity;
                    mappings_.erase(it);
#endif
                    reply(response, 409, {{"error_code", "OCR_IN_USE"}});
                    return;
                }
            } else {
                if (mappings_.size() >= 64) {
                    throw std::invalid_argument("Duplicate or exhausted mapping");
                }
                try {
                    mappings_.emplace(name, std::make_shared<Mapping>(name, bytes, owner, pid));
                } catch (const Shared_Memory_Error&) {
                    reply(response, 409, {{"error_code", "OCR_IN_USE"}});
                    return;
                }
            }
        } else {
            auto it = mappings_.find(name);
            if (it == mappings_.end() || it->second->client != owner) {
                throw std::invalid_argument("Mapping owner mismatch");
            }
            // Erasing drops only the map reference; any in-flight inference retains its shared_ptr pin.
            mappings_.erase(it);
        }
        response.set_content("Success.", "text/plain");
        return;
    }
#endif

    throw std::invalid_argument("Unsupported control route");
}

void OcrServer::handle_inference(
        const httplib::Request& request,
        const Json& body,
        httplib::Response& response
)
{
    // Hold shared inference gate so concurrent /release_model or /release_all cannot unload mid-request.
    std::shared_lock<std::shared_mutex> infer_guard(inference_mutex_);
    const auto start = Clock::now();
    const auto elapsed = [&]() {
        return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count();
    };
    auto& engine = BAASOCR::shared();
    const auto& route = request.path;
    const auto owner = request.get_header_value("X-BAAS-Client");

    const auto lang = body.at("language").get<std::string>();
    if (!engine.language_inited(lang)) {
        throw std::invalid_argument("Uninitialized language");
    }
    const auto& input = body.at("image");
    const auto method = checked_number(input.at("pass_method"), 0, 2);

    // Keep the mapped SHM pinned for the entire inference call to prevent UAF on release/crash.
    std::shared_ptr<Mapping> pinned_mapping;
    cv::Mat image;
    if (method == 0) {
#ifdef __ANDROID__
        throw std::invalid_argument("Shared memory unavailable");
#else
        const auto& shape = input.at("resolution");
        if (!shape.is_array() || shape.size() != 2) {
            throw std::invalid_argument("Invalid resolution");
        }
        const int width = checked_number(shape.at(0), 1, 16384);
        const int height = checked_number(shape.at(1), 1, 16384);
        const auto shm_name = input.at("shared_memory_name").get<std::string>();
        {
            std::lock_guard<std::mutex> lock(mappings_mutex_);
            std::erase_if(mappings_, [](const auto& entry) { return entry.second->expired(); });
            auto it = mappings_.find(shm_name);
            if (it == mappings_.end()) {
                throw std::invalid_argument("Missing image mapping");
            }
            pinned_mapping = it->second;
        }
        const std::uint64_t required_bytes =
                static_cast<std::uint64_t>(width) * static_cast<std::uint64_t>(height) * 3ULL;
        if (pinned_mapping->client != owner || required_bytes > pinned_mapping->capacity) {
            throw std::invalid_argument("Invalid image mapping");
        }
        image = cv::Mat(height, width, CV_8UC3, pinned_mapping->block.get_data());
#endif
    } else if (method == 1) {
        image = decode_upload(request);
    } else {
        image = read_bgr_image(utf8_to_path(input.at("local_path").get<std::string>()));
    }
    if (image.empty()) {
        throw std::invalid_argument("Empty image");
    }

    const auto candidates = body.value("candidates", "");
    Json output;
    if (route == "/ocr_for_single_line") {
        TextLine line;
        engine.ocr_for_single_line(lang, image, line, "", candidates);
        output = {{"text", line.text}, {"char_scores", line.charScores}, {"ocr_time", line.time}};
    } else if (route == "/ocr") {
        OcrResult result;
        engine.ocr(lang, image, result, candidates);
        BAASOCR::ocrResult2json(
                result,
                output,
                static_cast<std::uint8_t>(option(body, "ret_options", 7, 0, 255))
        );
    } else {
        std::vector<TextBox> boxes;
        engine.get_text_boxes(lang, image, boxes);
        output["text_boxes"] = boxes;
    }
    output["time"] = elapsed();
    reply(response, 200, output);
}

BAAS_NAMESPACE_END
