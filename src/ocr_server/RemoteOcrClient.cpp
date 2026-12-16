#include "ocr_server/RemoteOcrClient.h"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <stdexcept>
#include <system_error>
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
const httplib::Headers inference_headers{{"X-BAAS-Priority", "high"}};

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
    Slot(const std::string& url, const std::string& token, const std::string& owner, std::size_t index)
        : client(url), name("b_" + owner.substr(0, 20) + "_" + std::to_string(index))
    {
#ifndef _WIN32
        name.insert(0, "/");
#endif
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
                client.set_read_timeout(0, 200000);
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
    bool busy = false;
    bool retired = false;
};

struct RemoteOcrClient::Lease {
    explicit Lease(RemoteOcrClient& pool)
        : pool(pool), slot(acquire(pool))
    {
    }

    static Slot& acquire(RemoteOcrClient& pool)
    {
        std::unique_lock lock(pool.mutex_);
        const auto idle = [](const auto& slot) { return !slot->busy && !slot->retired; };
        if (!pool.available_.wait_for(lock, std::chrono::milliseconds(500), [&]() {
                return std::any_of(pool.slots_.begin(), pool.slots_.end(), idle);
            })) {
            throw std::runtime_error("No available OCR slot");
        }
        auto& slot = **std::find_if(pool.slots_.begin(), pool.slots_.end(), idle);
        slot.busy = true;
        return slot;
    }

    ~Lease()
    {
        std::lock_guard lock(pool.mutex_);
        slot.retired = !completed;
        slot.busy = false;
        pool.available_.notify_one();
    }

    RemoteOcrClient& pool;
    Slot& slot;
    bool completed = false;
};

RemoteOcrClient::RemoteOcrClient(
        const std::string& url,
        const std::string& token,
        const std::string& client_id,
        const nlohmann::json& expected
)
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
        slots_[i] = std::make_unique<Slot>(url, token, client_id, i);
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

void RemoteOcrClient::init_languages(const std::vector<std::string>& languages)
{
    Lease lease(*this);
    const Json data = {{"language", languages}};
    lease.slot.client.set_read_timeout(8, 0);
    const auto response = lease.slot.client.Post("/init_model", data.dump(), "application/json");
    lease.completed = static_cast<bool>(response);
    const auto codes = read_response(response).at("ret").get<std::vector<int>>();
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
    Lease lease(*this);
    auto& slot = lease.slot;
    slot.client.set_read_timeout(3, 0);
    Json data = {{"language", language}, {"candidates", candidates}};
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
        lease.completed = true;
        return read_response(slot.client.Post(route, inference_headers, files));
    }
    cv::Mat compact(image.rows, image.cols, CV_8UC3, slot.block->get_data());
    image.copyTo(compact);
    data["image"] = {
        {"pass_method", 0}, {"resolution", {image.cols, image.rows}}, {"shared_memory_name", slot.name}
    };
    const auto response = slot.client.Post(route, inference_headers, data.dump(), "application/json");
    lease.completed = static_cast<bool>(response);
    return read_response(response);
}

TextLine RemoteOcrClient::ocr_for_single_line(
        const std::string& language,
        const cv::Mat& image,
        const std::string& candidates
)
{
    const auto data = infer("/ocr_for_single_line", language, image, candidates);
    return {data.at("text").get<std::string>(), data.at("char_scores").get<std::vector<float>>(),
            data.at("ocr_time").get<double>()};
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
