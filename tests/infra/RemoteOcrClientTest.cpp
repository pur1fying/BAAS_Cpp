#include <array>
#include <filesystem>
#include <future>
#include <iostream>
#include <stdexcept>
#include <string>

#include <opencv2/core.hpp>

#include "RuntimePaths.h"
#include "ocr_server/OcrServer.h"
#include "ocr_server/RemoteOcrClient.h"
#include "utils/BAASImageUtil.h"

int main()
{
    try {
        baas::OcrServerConfig config;
        config.project_dir = baas::RuntimePaths::resolve_project_dir({});
        config.token = std::string(64, 'a');
        baas::OcrServer server(config);
        const int port = server.start();
        const auto url = "http://127.0.0.1:" + std::to_string(port);
        const auto dir = config.project_dir / "resource/ocr_models/test_images";
        const auto source = baas::read_bgr_image(dir / "en-us.png");
        cv::Mat padded(source.rows + 2, source.cols + 7, CV_8UC3, cv::Scalar::all(255));
        const cv::Rect area(2, 1, source.cols, source.rows);
        source.copyTo(padded(area));
        {
            baas::RemoteOcrClient client(url, config.token, std::string(24, 'b'));
            client.init_languages({"en-us"});
            std::array<std::future<std::string>, 4> requests;
            for (auto& pending : requests) {
                pending = std::async(std::launch::async, [&]() {
                    const auto roi = padded(area);
                    return client.ocr_for_single_line("en-us", roi, "").text;
                });
            }
            for (auto& pending : requests) {
                if (pending.get() != "I love Aris") {
                    throw std::runtime_error("Concurrent strided OCR mismatch");
                }
            }
            cv::Mat large(380, 520, CV_8UC3, cv::Scalar::all(255));
            source.copyTo(large(area));
            const auto response = client.ocr("en-us", large, "");
            if (response.strRes.find("Aris") == std::string::npos) {
                throw std::runtime_error("Multipart fallback mismatch");
            }
        }
        server.stop();
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << std::endl;
        return 1;
    }
}
