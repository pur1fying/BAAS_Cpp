#ifndef BAAS_CPP_OCR_SERVER_REMOTEOCRCLIENT_H_
#define BAAS_CPP_OCR_SERVER_REMOTEOCRCLIENT_H_

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "ocr_server/IOcrBackend.h"

BAAS_NAMESPACE_BEGIN

struct RemoteOcrClientOptions {
    int infer_read_timeout_ms = 3000;
    int init_read_timeout_ms = 8000;
    int max_503_retries = 3;
    int max_retry_after_ms = 1000;
};

class RemoteOcrClient final : public IOcrBackend {
public:
    RemoteOcrClient(
            const std::string& url,
            const std::string& token,
            const std::string& client_id,
            const nlohmann::json& expected = nullptr,
            RemoteOcrClientOptions options = {}
    );
    ~RemoteOcrClient() override;

    void init_languages(const std::vector<std::string>& languages) override;
    TextLine ocr_for_single_line(
            const std::string& language,
            const cv::Mat& image,
            const std::string& candidates
    ) override;
    OcrResult ocr(
            const std::string& language,
            const cv::Mat& image,
            const std::string& candidates
    ) override;

    [[nodiscard]] std::vector<std::string> active_slot_names() const;
    [[nodiscard]] std::size_t retired_slot_count() const noexcept;
    [[nodiscard]] std::size_t pending_release_count() const noexcept;

private:
    struct Slot;
    struct Lease;
    nlohmann::json infer(
            const std::string& route,
            const std::string& language,
            const cv::Mat& image,
            const std::string& candidates
    );
    std::unique_ptr<Slot> allocate_slot(std::size_t sequence, int open_read_timeout_ms);
    void record_unreleased_slot(std::string slot_name);
    void drain_pending_releases(Slot& slot, int timeout_ms) noexcept;

    std::string url_;
    std::string token_;
    std::string client_id_;
    RemoteOcrClientOptions options_;
    mutable std::mutex mutex_;
    std::condition_variable available_;
    std::array<std::unique_ptr<Slot>, 4> slots_;
    std::array<bool, 4> busy_{false, false, false, false};
    std::size_t next_slot_seq_ = 0;
    std::vector<std::string> pending_release_slots_;
    std::atomic<std::size_t> pending_release_count_{0};
    std::atomic<std::size_t> retired_slot_count_{0};
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_OCR_SERVER_REMOTEOCRCLIENT_H_
