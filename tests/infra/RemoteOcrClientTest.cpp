#include <array>
#include <chrono>
#include <cstddef>
#include <filesystem>
#include <future>
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include <opencv2/core.hpp>

#include "RuntimePaths.h"
#include "ocr_server/OcrPriorityScheduler.h"
#include "ocr_server/OcrServer.h"
#include "ocr_server/RemoteOcrClient.h"
#include "utils/BAASImageUtil.h"

namespace {

void wait_for_tickets(
        baas::OcrPriorityScheduler& scheduler,
        std::size_t high,
        std::size_t normal
)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (true) {
        const auto state = scheduler.status();
        if (state.active && state.high == high && state.normal == normal) {
            return;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            scheduler.stop();
            throw std::runtime_error("Worker tickets did not arrive");
        }
        std::this_thread::yield();
    }
}

void check_default_timeout()
{
    baas::OcrPriorityScheduler scheduler(2);
    bool executed = false;
    std::future<bool> pending;
    // Keep the worker occupied until the default high-priority deadline expires.
    const bool completed = scheduler.run(false, [&]() {
        pending = std::async(std::launch::async, [&]() {
            return scheduler.run(true, [&]() { executed = true; });
        });
        if (pending.wait_for(std::chrono::seconds(2)) != std::future_status::ready) {
            scheduler.stop();
            throw std::runtime_error("High-priority wait exceeded its bound");
        }
        const auto state = scheduler.status();
        if (pending.get() || executed || !state.active || state.high != 0) {
            throw std::runtime_error("Expired high-priority operation ran or remained queued");
        }
    });
    if (!completed || !scheduler.run(true, []() {})) {
        throw std::runtime_error("Expired ticket blocked subsequent work");
    }
}

void check_fair_queue()
{
    baas::OcrPriorityScheduler scheduler(10, std::chrono::seconds(5));
    std::string order;
    std::vector<std::future<bool>> waiting;
    // Keep the worker occupied while other threads acquire their tickets.
    scheduler.run(false, [&]() {
        for (const bool high : {false, true, true, true, true, true}) {
            waiting.push_back(std::async(std::launch::async, [&, high]() {
                return scheduler.run(high, [&]() { order.push_back(high ? 'H' : 'N'); });
            }));
        }
        wait_for_tickets(scheduler, 5, 1);
        if (scheduler.run(true, []() {})) {
            throw std::runtime_error("Full queue accepted extra work");
        }
    });
    for (auto& pending : waiting) {
        if (!pending.get()) {
            throw std::runtime_error("Queued work was lost");
        }
    }
    if (order != "HHHHNH") {
        throw std::runtime_error("Unexpected service order: " + order);
    }
    try {
        scheduler.run(false, []() { throw std::invalid_argument("fixture"); });
        throw std::runtime_error("Scheduler swallowed the operation exception");
    } catch (const std::invalid_argument& error) {
        if (std::string(error.what()) != "fixture") {
            throw;
        }
    }
    if (!scheduler.run(false, []() {})) {
        throw std::runtime_error("Failed operation did not release its slot");
    }
}

void check_stop_wakes_waiters()
{
    baas::OcrPriorityScheduler scheduler(2, std::chrono::seconds(5));
    std::vector<std::future<bool>> waiting;
    const bool completed = scheduler.run(false, [&]() {
        for (const bool high : {false, true}) {
            waiting.push_back(std::async(std::launch::async, [&, high]() {
                return scheduler.run(high, []() {
                    throw std::runtime_error("Stopped queue executed pending work");
                });
            }));
        }
        wait_for_tickets(scheduler, 1, 1);
        scheduler.stop();
        // Both callers must wake before the active operation releases its slot.
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        for (auto& pending : waiting) {
            if (pending.wait_until(deadline) != std::future_status::ready || pending.get()) {
                throw std::runtime_error("Stop did not cancel both queues");
            }
        }
        const auto state = scheduler.status();
        if (!state.active || state.high || state.normal) {
            throw std::runtime_error("Stop lost the active operation or retained queued work");
        }
    });
    if (!completed || scheduler.status().active || scheduler.run(true, []() {})) {
        throw std::runtime_error("Stopped queue failed to drain or accepted work");
    }
}

} // namespace

int main()
{
    try {
        check_fair_queue();
        check_default_timeout();
        check_stop_wakes_waiters();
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
