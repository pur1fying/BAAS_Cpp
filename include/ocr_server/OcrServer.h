#ifndef BAAS_CPP_OCR_SERVER_OCRSERVER_H_
#define BAAS_CPP_OCR_SERVER_OCRSERVER_H_

#include <atomic>
#include <cstddef>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>

#include <nlohmann/json.hpp>

#include "BAASLocalHttp.h"
#include "ocr_server/OcrPriorityScheduler.h"

BAAS_NAMESPACE_BEGIN

struct OcrServerConfig {
    std::filesystem::path project_dir;
    std::string host = "127.0.0.1";
    int port = 0;
    std::string token;
    std::string instance_id;
    std::string generation;
    std::size_t max_queue = 32;
};

class OcrServer {
public:
    explicit OcrServer(OcrServerConfig config);
    ~OcrServer();

    int start();
    void stop();
    bool running() const;
    nlohmann::json health() const;

private:
    struct Mapping;
    void handle(const httplib::Request& request, httplib::Response& response);
    void dispatch(const httplib::Request& request, httplib::Response& response);
    void register_routes();

    OcrServerConfig config_;
    OcrPriorityScheduler scheduler_;
    httplib::Server server_;
    std::thread listener_;
    std::atomic<bool> failed_ = false;
    mutable std::mutex status_mutex_;
    std::set<std::string> loaded_;
    int active_gpu_ = -1;
    bool initialized_ = false;
    std::map<std::string, std::unique_ptr<Mapping>> mappings_;
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_OCR_SERVER_OCRSERVER_H_
