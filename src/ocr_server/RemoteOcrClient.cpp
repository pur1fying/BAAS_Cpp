#include "ocr_server/RemoteOcrClient.h"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <stdexcept>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include <httplib.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <unistd.h>
#endif
#include <opencv2/imgcodecs.hpp>

#include "BAASExternalIPC.h"
#include "BAAS_version.h"

BAAS_NAMESPACE_BEGIN

namespace {

using Json = nlohmann::json;
constexpr std::size_t capacity = 512 * 1024;
constexpr int kDefaultRetryAfterMs = 100;
constexpr int kMinRetryAfterMs = 10;
const httplib::Headers inference_headers{{"X-BAAS-Priority", "high"}};

void set_client_read_timeout_ms(httplib::Client& client, int timeout_ms)
{
    const int clamped = (std::max)(timeout_ms, 50);
    client.set_read_timeout(clamped / 1000, (clamped % 1000) * 1000);
}

int parse_retry_after_ms(const std::string& body, int max_retry_after_ms) noexcept
{
    const int max_delay = (std::max)(max_retry_after_ms, kMinRetryAfterMs);
    int delay_ms = (std::min)(kDefaultRetryAfterMs, max_delay);
    try {
        const auto parsed = Json::parse(body);
        if (parsed.is_object() && parsed.contains("retry_after_ms") &&
            parsed.at("retry_after_ms").is_number_integer()) {
            const auto value = parsed.at("retry_after_ms").get<std::int64_t>();
            if (value < kMinRetryAfterMs) {
                delay_ms = kMinRetryAfterMs;
            } else if (value > max_delay) {
                delay_ms = max_delay;
            } else {
                delay_ms = static_cast<int>(value);
            }
        }
    } catch (...) {
    }
    return delay_ms;
}

std::string build_slot_name(const std::string& owner, std::size_t sequence)
{
    const std::string seq_str = std::to_string(sequence);
    // Keep POSIX shm_open names within macOS 30-byte limits (including optional leading '/').
    constexpr std::size_t kMaxPosixNameLen = 30;
#ifdef _WIN32
    constexpr std::size_t kPrefixOverhead = 3; // "b_" + "_"
#else
    constexpr std::size_t kPrefixOverhead = 4; // "/b_" + "_"
#endif
    const std::size_t max_owner_len = kMaxPosixNameLen > (kPrefixOverhead + seq_str.size())
            ? (std::min)(std::size_t{20}, kMaxPosixNameLen - kPrefixOverhead - seq_str.size())
            : std::size_t{1};
    std::string name = "b_" + owner.substr(0, max_owner_len) + "_" + seq_str;
#ifndef _WIN32
    name.insert(0, "/");
#endif
    return name;
}

void check_response(const httplib::Result& result, const std::string& operation)
{
    if (!result) {
        throw std::runtime_error(operation + ": " + httplib::to_string(result.error()));
    }
    if (result->status != 200) {
        throw std::runtime_error(operation + ": HTTP " + std::to_string(result->status));
    }
}

Json read_response(const httplib::Result& result)
{
    check_response(result, "Remote OCR request failed");
    return Json::parse(result->body);
}

} // namespace

struct RemoteOcrClient::Slot {
    Slot(
            const std::string& url,
            const std::string& token,
            const std::string& owner,
            std::size_t sequence
    )
        : client(url),
          name(build_slot_name(owner, sequence))
    {
        client.set_connection_timeout(1, 0);
        // Slot setup may queue behind a cold model load. Only inference uses the high-priority lane.
        client.set_read_timeout(8, 0);
        client.set_write_timeout(2, 0);
        client.set_keep_alive(true);
        client.set_follow_location(false);
        client.set_default_headers({
            {"Authorization", "Bearer " + token},
            {"X-BAAS-Client", owner}
        });
    }

    void open()
    {
#ifdef _WIN32
        const auto pid = GetCurrentProcessId();
#else
        const auto pid = getpid();
#endif
        const Json data = {{"shared_memory_name", name}, {"size", capacity}, {"client_pid", pid}};
        const auto result = client.Post("/create_shared_memory", data.dump(), "application/json");
        check_response(result, "Cannot reserve OCR slot");
        created = true;
        block = std::make_unique<shm_core>(name, 0);
        if (block->size < capacity) {
            throw std::runtime_error("Invalid OCR slot size");
        }
    }

    ~Slot()
    {
        if (block) {
            block->safe_release();
        }
        if (created) {
            try {
                const Json data = {{"name", name}};
                client.set_connection_timeout(0, 200000);
                client.set_read_timeout(0, 200000);
                client.set_write_timeout(0, 200000);
                client.Post("/release_shared_memory", data.dump(), "application/json");
            } catch (...) {
                // A disconnected server releases its own mappings on shutdown.
            }
        }
    }

    httplib::Client client;
    std::string name;
    std::unique_ptr<shm_core> block;
    bool created = false;
};

struct RemoteOcrClient::Lease {
    explicit Lease(RemoteOcrClient& owner_pool)
        : pool(owner_pool)
    {
        std::size_t seq_to_open = 0;
        bool need_replacement = false;
        {
            std::unique_lock<std::mutex> lock(pool.mutex_);
            const auto find_idle = [&]() -> std::size_t {
                for (std::size_t i = 0; i < pool.slots_.size(); ++i) {
                    if (!pool.busy_[i]) {
                        return i;
                    }
                }
                return pool.slots_.size();
            };
            if (!pool.available_.wait_for(lock, std::chrono::milliseconds(500), [&]() {
                    return find_idle() < pool.slots_.size();
                })) {
                throw std::runtime_error("No available OCR slot");
            }
            slot_index = find_idle();
            pool.busy_[slot_index] = true;
            if (!pool.slots_[slot_index]) {
                need_replacement = true;
                seq_to_open = pool.next_slot_seq_++;
            }
        }

        if (need_replacement) {
            try {
                auto replacement = pool.allocate_slot(seq_to_open);
                std::lock_guard<std::mutex> lock(pool.mutex_);
                pool.slots_[slot_index] = std::move(replacement);
            } catch (...) {
                std::lock_guard<std::mutex> lock(pool.mutex_);
                pool.busy_[slot_index] = false;
                pool.available_.notify_one();
                throw;
            }
        }

        slot = pool.slots_[slot_index].get();
    }

    ~Lease()
    {
        std::unique_ptr<Slot> stale_slot;
        std::size_t replacement_seq = 0;
        {
            std::lock_guard<std::mutex> lock(pool.mutex_);
            if (retire_slot) {
                stale_slot = std::move(pool.slots_[slot_index]);
                pool.retired_slot_count_.fetch_add(1, std::memory_order_relaxed);
                replacement_seq = pool.next_slot_seq_++;
            } else {
                pool.busy_[slot_index] = false;
                pool.available_.notify_one();
                return;
            }
        }

        // Destroy the retired slot outside the pool lock, then eagerly allocate a fresh slot.
        stale_slot.reset();
        std::unique_ptr<Slot> replacement;
        try {
            replacement = pool.allocate_slot(replacement_seq);
        } catch (...) {
            // Leave the slot empty so a subsequent request allocates a fresh slot once recovered.
        }
        {
            std::lock_guard<std::mutex> lock(pool.mutex_);
            pool.slots_[slot_index] = std::move(replacement);
            pool.busy_[slot_index] = false;
            pool.available_.notify_one();
        }
    }

    RemoteOcrClient& pool;
    std::size_t slot_index = 0;
    Slot* slot = nullptr;
    bool retire_slot = false;
};

std::unique_ptr<RemoteOcrClient::Slot> RemoteOcrClient::allocate_slot(std::size_t sequence)
{
    auto slot = std::make_unique<Slot>(url_, token_, client_id_, sequence);
    slot->open();
    return slot;
}

RemoteOcrClient::RemoteOcrClient(
        const std::string& url,
        const std::string& token,
        const std::string& client_id,
        const nlohmann::json& expected,
        RemoteOcrClientOptions options
)
    : url_(url),
      token_(token),
      client_id_(client_id),
      options_(options)
{
    const std::string prefix = url.starts_with("http://[::1]:") ? "http://[::1]:" : "http://127.0.0.1:";
    if (!url.starts_with(prefix) || token.size() != 64 || client_id.size() < 20 ||
        token.find_first_not_of("0123456789abcdefABCDEF") != std::string::npos ||
        client_id.find_first_not_of("0123456789abcdef") != std::string::npos) {
        throw std::invalid_argument("Invalid local OCR endpoint or credential");
    }
    const auto end = url.data() + url.size();
    int port = 0;
    const auto parsed = std::from_chars(url.data() + prefix.size(), end, port);
    if (parsed.ec != std::errc{} || parsed.ptr != end || port < 1 || port > 65535) {
        throw std::invalid_argument("Invalid OCR port");
    }
    for (std::size_t i = 0; i < slots_.size(); ++i) {
        slots_[i] = std::make_unique<Slot>(url_, token_, client_id_, next_slot_seq_++);
        if (i == 0) {
            const auto health = read_response(slots_[i]->client.Get("/health"));
            if (!expected.is_null()) {
                for (const auto& key : {"pid", "generation", "instance_id"}) {
                    if (expected.at(key) != health.at(key)) {
                        throw std::runtime_error("Stale OCR discovery record");
                    }
                }
            }
            const auto features = health.at("capabilities").get<std::vector<std::string>>();
            if (health.at("protocol_version") != 1 || health.at("commit") != GIT_HASH) {
                throw std::runtime_error("Incompatible OCR instance");
            }
            for (const auto& key : {"ocr.shm.v1", "ocr.http.v1", "ocr.auth_token.v1"}) {
                if (std::find(features.begin(), features.end(), key) == features.end()) {
                    throw std::runtime_error("Missing remote OCR capability");
                }
            }
        }
        slots_[i]->open();
    }
}

RemoteOcrClient::~RemoteOcrClient() = default;

std::vector<std::string> RemoteOcrClient::active_slot_names() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<std::string> names;
    names.reserve(slots_.size());
    for (const auto& slot : slots_) {
        if (slot) {
            names.push_back(slot->name);
        }
    }
    return names;
}

std::size_t RemoteOcrClient::retired_slot_count() const noexcept
{
    return retired_slot_count_.load(std::memory_order_relaxed);
}

void RemoteOcrClient::init_languages(const std::vector<std::string>& languages)
{
    Lease lease(*this);
    const Json data = {{"language", languages}};
    set_client_read_timeout_ms(lease.slot->client, options_.init_read_timeout_ms);
    for (int attempt = 0; ; ++attempt) {
        const auto response = lease.slot->client.Post("/init_model", data.dump(), "application/json");
        if (!response) {
            lease.retire_slot = true;
            check_response(response, "Remote OCR request failed");
        }
        if (response->status == 503 && attempt < options_.max_503_retries) {
            const int delay_ms = parse_retry_after_ms(response->body, options_.max_retry_after_ms);
            std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms));
            continue;
        }
        const auto codes = read_response(response).at("ret").get<std::vector<int>>();
        if (codes.size() != languages.size() || std::find(codes.begin(), codes.end(), 0) != codes.end()) {
            throw std::runtime_error("Remote OCR initialization failed");
        }
        return;
    }
}

Json RemoteOcrClient::infer(
        const std::string& route,
        const std::string& language,
        const cv::Mat& image,
        const std::string& candidates
)
{
    if (image.empty() || image.type() != CV_8UC3) {
        throw std::invalid_argument("Expected a non-empty BGR image");
    }
    Lease lease(*this);
    auto& slot = *lease.slot;
    set_client_read_timeout_ms(slot.client, options_.infer_read_timeout_ms);
    Json data = {{"language", language}, {"candidates", candidates}, {"pri", 9}};
    if (image.total() > capacity / 3) {
        std::vector<unsigned char> png;
        if (!cv::imencode(".png", image, png)) {
            throw std::runtime_error("Cannot encode OCR image");
        }
        data["image"] = {{"pass_method", 1}};
        const httplib::MultipartFormDataItems files = {
            {"data", data.dump(), "", "application/json"},
            {"image", std::string(png.begin(), png.end()), "image.png", "image/png"}
        };
        for (int attempt = 0; ; ++attempt) {
            const auto response = slot.client.Post(route, inference_headers, files);
            if (!response) {
                lease.retire_slot = true;
                check_response(response, "Remote OCR request failed");
            }
            if (response->status == 503 && attempt < options_.max_503_retries) {
                const int delay_ms = parse_retry_after_ms(response->body, options_.max_retry_after_ms);
                std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms));
                continue;
            }
            return read_response(response);
        }
    }

    cv::Mat compact(image.rows, image.cols, CV_8UC3, slot.block->get_data());
    image.copyTo(compact);
    data["image"] = {
        {"pass_method", 0},
        {"resolution", {image.cols, image.rows}},
        {"shared_memory_name", slot.name}
    };
    const std::string payload = data.dump();
    for (int attempt = 0; ; ++attempt) {
        const auto response = slot.client.Post(route, inference_headers, payload, "application/json");
        if (!response) {
            lease.retire_slot = true;
            check_response(response, "Remote OCR request failed");
        }
        if (response->status == 503 && attempt < options_.max_503_retries) {
            const int delay_ms = parse_retry_after_ms(response->body, options_.max_retry_after_ms);
            std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms));
            continue;
        }
        return read_response(response);
    }
}

TextLine RemoteOcrClient::ocr_for_single_line(
        const std::string& language,
        const cv::Mat& image,
        const std::string& candidates
)
{
    const auto data = infer("/ocr_for_single_line", language, image, candidates);
    return {
        data.at("text").get<std::string>(),
        data.at("char_scores").get<std::vector<float>>(),
        data.at("ocr_time").get<double>()
    };
}

OcrResult RemoteOcrClient::ocr(
        const std::string& language,
        const cv::Mat& image,
        const std::string& candidates
)
{
    const auto data = infer("/ocr", language, image, candidates);
    OcrResult result;
    result.strRes = data.at("str_res");
    result.dbNetTime = data.at("dbNet_time");
    result.detectTime = data.at("full_detection_time");
    for (const auto& row : data.at("text_list")) {
        TextBlock block;
        block.text = row.at("text");
        block.charScores = row.at("char_scores").get<std::vector<float>>();
        block.crnnTime = row.at("crnn_time");
        block.angleIndex = row.at("angle_net").at("index");
        block.angleScore = row.at("angle_net").at("score");
        block.angleTime = row.at("angle_net").at("time");
        for (const auto& point : row.at("position")) {
            block.boxPoint.emplace_back(point.at(0).get<int>(), point.at(1).get<int>());
        }
        if (block.boxPoint.size() != 4) {
            throw std::runtime_error("Invalid OCR bounding box");
        }
        result.textBlocks.push_back(std::move(block));
    }
    return result;
}

BAAS_NAMESPACE_END
