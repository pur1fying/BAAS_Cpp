#ifndef BAAS_CPP_OCR_SERVER_REMOTEOCRCLIENT_H_
#define BAAS_CPP_OCR_SERVER_REMOTEOCRCLIENT_H_

#include <array>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <string>

#include <nlohmann/json.hpp>

#include "ocr_server/IOcrBackend.h"

BAAS_NAMESPACE_BEGIN

class RemoteOcrClient final : public IOcrBackend {
public:
    RemoteOcrClient(
            const std::string& url,
            const std::string& token,
            const std::string& client_id,
            const nlohmann::json& expected = nullptr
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

private:
    struct Slot;
    struct Lease;
    nlohmann::json infer(
            const std::string& route,
            const std::string& language,
            const cv::Mat& image,
            const std::string& candidates
    );

    std::mutex mutex_;
    std::condition_variable available_;
    std::array<std::unique_ptr<Slot>, 4> slots_;
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_OCR_SERVER_REMOTEOCRCLIENT_H_
