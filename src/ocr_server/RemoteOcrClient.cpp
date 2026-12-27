#include "ocr_server/RemoteOcrClient.h"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <iterator>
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
constexpr int kReleaseTimeoutMs = 150;
const httplib::Headers inference_headers{{"X-BAAS-Priority", "high"}};

void set_client_timeouts_ms(
        httplib::Client& client,
        int read_timeout_ms,
        int max_connect_ms = 1000,
        int max_write_ms = 2000
)
{
    const int read_ms = (std::max)(read_timeout_ms, 50);
    const int connect_ms = (std::min)(read_ms, max_connect_ms);
    const int write_ms = (std::min)(read_ms, max_write_ms);
    client.set_connection_timeout(connect_ms / 1000, (connect_ms % 1000) * 1000);
    client.set_read_timeout(read_ms / 1000, (read_ms % 1000) * 1000);
    client.set_write_timeout(write_ms / 1000, (write_ms % 1000) * 1000);
}

bool try_release_remote_slot(
        httplib::Client& client,
        const std::string& slot_name,
        int timeout_ms
) noexcept
{
    try {
        const Json data = {{"name", slot_name}};
        set_client_timeouts_ms(client, timeout_ms, timeout_ms, timeout_ms);
        const auto res = client.Post("/release_shared_memory", data.dump(), "application/json");
        // HTTP 200 means released; HTTP 400 means the mapping is already gone on the server.
        return res && (res->status == 200 || res->status == 400);
    } catch (...) {
        return false;
    }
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

template <typename RequestFn>
httplib::Result send_with_503_backoff(
        bool& retire_slot,
        const RemoteOcrClientOptions& options,
        RequestFn&& send_request
)
{
    for (int attempt = 0; ; ++attempt) {
        auto response = send_request();
        if (!response) {
            retire_slot = true;
            check_response(response, "Remote OCR request failed");
        }
        if (response->status == 503 && attempt < options.max_503_retries) {
            const int delay_ms = parse_retry_after_ms(response->body, options.max_retry_after_ms);
            std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms));
            continue;
        }
        return response;
    }
}

} // namespace

struct RemoteOcrClient::Slot {
    Slot(
            const std::string& url,
            const std::string& token,
            const std::string& owner,
            std::size_t sequence,
            int open_read_timeout_ms
    )
        : client(url),
          name(build_slot_name(owner, sequence))
    {
        set_client_timeouts_ms(client, open_read_timeout_ms);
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

    bool release_remote_best_effort(int timeout_ms = kReleaseTimeoutMs) noexcept
    {
        if (block) {
            block->safe_release();
        }
        if (!created) {
            return true;
        }
        created = false;
        return try_release_remote_slot(client, name, timeout_ms);
    }

    ~Slot()
    {
        if (block) {
            block->safe_release();
        }
        if (created) {
            (void)release_remote_best_effort(kReleaseTimeoutMs);
        }
    }

    httplib::Client client;
    std::string name;
    std::unique_ptr<shm_core> block;
    bool created = false;
};

struct RemoteOcrClient::Lease {
    Lease(RemoteOcrClient& owner_pool, int open_read_timeout_ms)
        : pool(owner_pool)
    {
        std::size_t seq_to_open = 0;
        bool need_replacement = false;
        {
            std::unique_lock<std::mutex> lock(pool.mutex_);
            const auto find_idle = [&]() -> std::size_t {
                std::size_t empty_idle = pool.slots_.size();
                for (std::size_t i = 0; i < pool.slots_.size(); ++i) {
                    if (!pool.busy_[i]) {
                        if (pool.slots_[i] != nullptr) {
                            return i;
                        }
                        if (empty_idle == pool.slots_.size()) {
                            empty_idle = i;
                        }
                    }
                }
                return empty_idle;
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
                auto replacement = pool.allocate_slot(seq_to_open, open_read_timeout_ms);
                std::lock_guard<std::mutex> lock(pool.mutex_);
                pool.slots_[slot_index] = std::move(replacement);
            } catch (...) {
                std::lock_guard<std::mutex> lock(pool.mutex_);
                pool.busy_[slot_index] = false;
                pool.available_.notify_one();
                throw;
            }
        }
    }

    [[nodiscard]] Slot& slot() const noexcept
    {
        return *pool.slots_[slot_index];
    }

    ~Lease()
    {
        std::unique_ptr<Slot> stale_slot;
        {
            std::lock_guard<std::mutex> lock(pool.mutex_);
            if (retire_slot) {
                stale_slot = std::move(pool.slots_[slot_index]);
                pool.retired_slot_count_.fetch_add(1, std::memory_order_relaxed);
            }
            // Release busy immediately; replacement happens lazily on the next Lease().
            pool.busy_[slot_index] = false;
            pool.available_.notify_one();
        }

        if (stale_slot) {
            const std::string stale_name = stale_slot->name;
            const bool released = stale_slot->release_remote_best_effort(kReleaseTimeoutMs);
            stale_slot.reset();
            if (!released) {
                pool.record_unreleased_slot(stale_name);
            }
        }
    }

    RemoteOcrClient& pool;
    std::size_t slot_index = 0;
    bool retire_slot = false;
};

std::unique_ptr<RemoteOcrClient::Slot> RemoteOcrClient::allocate_slot(
        std::size_t sequence,
        int open_read_timeout_ms
)
{
    auto slot = std::make_unique<Slot>(url_, token_, client_id_, sequence, open_read_timeout_ms);
    if (pending_release_count_.load(std::memory_order_acquire) > 0) {
        drain_pending_releases(*slot, (std::min)(open_read_timeout_ms, kReleaseTimeoutMs));
        set_client_timeouts_ms(slot->client, open_read_timeout_ms);
    }
    try {
        slot->open();
    } catch (...) {
        if (slot->created) {
            const std::string failed_name = slot->name;
            const bool released = slot->release_remote_best_effort(kReleaseTimeoutMs);
            if (!released) {
                record_unreleased_slot(failed_name);
            }
        }
        throw;
    }
    return slot;
}

void RemoteOcrClient::record_unreleased_slot(std::string slot_name)
{
    if (slot_name.empty()) {
        return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (std::find(pending_release_slots_.begin(), pending_release_slots_.end(), slot_name) ==
        pending_release_slots_.end()) {
        pending_release_slots_.push_back(std::move(slot_name));
        pending_release_count_.store(pending_release_slots_.size(), std::memory_order_release);
    }
}

void RemoteOcrClient::drain_pending_releases(Slot& slot, int timeout_ms) noexcept
{
    std::vector<std::string> to_release;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (pending_release_slots_.empty()) {
            pending_release_count_.store(0, std::memory_order_release);
            return;
        }
        to_release.swap(pending_release_slots_);
        pending_release_count_.store(0, std::memory_order_release);
    }

    std::vector<std::string> remaining;
    for (std::size_t i = 0; i < to_release.size(); ++i) {
        if (!try_release_remote_slot(slot.client, to_release[i], timeout_ms)) {
            remaining.insert(
                    remaining.end(),
                    std::make_move_iterator(to_release.begin() + static_cast<std::ptrdiff_t>(i)),
                    std::make_move_iterator(to_release.end())
            );
            break;
        }
    }

    if (!remaining.empty()) {
        try {
            std::lock_guard<std::mutex> lock(mutex_);
            for (auto& name : remaining) {
                if (std::find(pending_release_slots_.begin(), pending_release_slots_.end(), name) ==
                    pending_release_slots_.end()) {
                    pending_release_slots_.push_back(std::move(name));
                }
            }
            pending_release_count_.store(pending_release_slots_.size(), std::memory_order_release);
        } catch (...) {
        }
    }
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
        slots_[i] = std::make_unique<Slot>(
                url_,
                token_,
                client_id_,
                next_slot_seq_++,
                options_.init_read_timeout_ms
        );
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

RemoteOcrClient::~RemoteOcrClient()
{
    std::array<std::unique_ptr<Slot>, 4> owned_slots;
    std::vector<std::string> pending;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        owned_slots = std::move(slots_);
        pending.swap(pending_release_slots_);
        pending_release_count_.store(0, std::memory_order_release);
    }

    bool server_reachable = true;
    for (auto& slot : owned_slots) {
        if (!slot) {
            continue;
        }
        if (slot->block) {
            slot->block->safe_release();
        }
        if (slot->created) {
            if (server_reachable) {
                server_reachable = slot->release_remote_best_effort(kReleaseTimeoutMs);
            } else {
                slot->created = false;
            }
        }
        slot.reset();
    }

    if (server_reachable && !pending.empty()) {
        try {
            httplib::Client cleanup_client(url_);
            cleanup_client.set_default_headers({
                {"Authorization", "Bearer " + token_},
                {"X-BAAS-Client", client_id_}
            });
            for (const auto& name : pending) {
                if (!try_release_remote_slot(cleanup_client, name, kReleaseTimeoutMs)) {
                    break;
                }
            }
        } catch (...) {
        }
    }
}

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

std::size_t RemoteOcrClient::pending_release_count() const noexcept
{
    return pending_release_count_.load(std::memory_order_acquire);
}

void RemoteOcrClient::init_languages(const std::vector<std::string>& languages)
{
    Lease lease(*this, options_.init_read_timeout_ms);
    auto& slot = lease.slot();
    const Json data = {{"language", languages}};
    const std::string payload = data.dump();
    set_client_timeouts_ms(slot.client, options_.init_read_timeout_ms);
    const auto response = send_with_503_backoff(lease.retire_slot, options_, [&]() {
        return slot.client.Post("/init_model", payload, "application/json");
    });
    const auto codes = read_response(response).at("ret").get<std::vector<int>>();
    if (pending_release_count_.load(std::memory_order_acquire) > 0) {
        drain_pending_releases(slot, kReleaseTimeoutMs);
    }
    if (codes.size() != languages.size() || std::find(codes.begin(), codes.end(), 0) != codes.end()) {
        throw std::runtime_error("Remote OCR initialization failed");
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
    Lease lease(*this, options_.infer_read_timeout_ms);
    auto& slot = lease.slot();
    set_client_timeouts_ms(slot.client, options_.infer_read_timeout_ms);
    Json data = {{"language", language}, {"candidates", candidates}, {"pri", 9}};
    Json parsed;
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
        const auto response = send_with_503_backoff(lease.retire_slot, options_, [&]() {
            return slot.client.Post(route, inference_headers, files);
        });
        parsed = read_response(response);
    } else {
        cv::Mat compact(image.rows, image.cols, CV_8UC3, slot.block->get_data());
        image.copyTo(compact);
        data["image"] = {
            {"pass_method", 0},
            {"resolution", {image.cols, image.rows}},
            {"shared_memory_name", slot.name}
        };
        const std::string payload = data.dump();
        const auto response = send_with_503_backoff(lease.retire_slot, options_, [&]() {
            return slot.client.Post(route, inference_headers, payload, "application/json");
        });
        parsed = read_response(response);
    }
    if (pending_release_count_.load(std::memory_order_acquire) > 0) {
        drain_pending_releases(slot, kReleaseTimeoutMs);
    }
    return parsed;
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
