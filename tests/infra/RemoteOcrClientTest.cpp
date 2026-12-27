#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <filesystem>
#include <future>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include <httplib.h>
#include <nlohmann/json.hpp>
#include <opencv2/core.hpp>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <unistd.h>
#endif

#include "BAASExternalIPC.h"
#include "RuntimePaths.h"
#include "ocr/BAASOCR.h"
#include "ocr_server/OcrPriorityScheduler.h"
#include "ocr_server/OcrServer.h"
#include "ocr_server/RemoteOcrClient.h"
#include "utils/BAASImageUtil.h"

namespace {

using Json = nlohmann::json;

int current_pid()
{
#ifdef _WIN32
    return static_cast<int>(GetCurrentProcessId());
#else
    return static_cast<int>(getpid());
#endif
}

void require_true(bool cond, const std::string& message)
{
    if (!cond) {
        throw std::runtime_error("RemoteOcrClientTest assertion failed: " + message);
    }
}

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

void check_priority_0_to_10_and_no_starvation()
{
    require_true(baas::OcrPriorityScheduler::clamp_priority(-10) == 0, "clamp negative priority");
    require_true(baas::OcrPriorityScheduler::clamp_priority(0) == 0, "clamp 0");
    require_true(baas::OcrPriorityScheduler::clamp_priority(5) == 5, "clamp 5");
    require_true(baas::OcrPriorityScheduler::clamp_priority(10) == 10, "clamp 10");
    require_true(baas::OcrPriorityScheduler::clamp_priority(42) == 10, "clamp >10");

    // 1. Distinct priorities 0..10 (including out-of-range clamped values) execute highest-first.
    {
        baas::OcrPriorityScheduler scheduler(16, std::chrono::seconds(5), 1, 0);
        std::vector<int> served;
        std::mutex served_mutex;
        std::vector<std::future<bool>> waiting;

        scheduler.run_with_priority(5, [&]() {
            const std::array<int, 5> priorities = {-5, 2, 5, 8, 99};
            for (const int pri : priorities) {
                waiting.push_back(std::async(std::launch::async, [&, pri]() {
                    return scheduler.run_with_priority(pri, [&, pri]() {
                        std::lock_guard<std::mutex> lock(served_mutex);
                        served.push_back(baas::OcrPriorityScheduler::clamp_priority(pri));
                    });
                }));
            }
            wait_for_tickets(scheduler, 2, 3);
        });

        for (auto& pending : waiting) {
            require_true(pending.get(), "all pri 0..10 queued tasks must succeed");
        }
        const std::vector<int> expected = {10, 8, 5, 2, 0};
        require_true(served == expected, "EEVDF priority ordering mismatch across 0..10");
    }

    // 2. Zero starvation: lowest priority (0) MUST eventually run under continuous pri=10 flood.
    {
        baas::OcrPriorityScheduler scheduler(32, std::chrono::seconds(5), 1, 0);
        std::atomic<bool> low_ran{false};
        std::atomic<int> high_before_low{0};
        std::atomic<bool> gate_open{false};
        std::mutex gate_mutex;
        std::condition_variable gate_cv;

        auto blocker = std::async(std::launch::async, [&]() {
            return scheduler.run_with_priority(5, [&]() {
                std::unique_lock<std::mutex> lock(gate_mutex);
                gate_cv.wait(lock, [&]() { return gate_open.load(); });
            });
        });

        while (!scheduler.status().active) {
            std::this_thread::yield();
        }

        auto low_task = std::async(std::launch::async, [&]() {
            return scheduler.run_with_priority(0, [&]() {
                low_ran.store(true, std::memory_order_release);
            });
        });

        wait_for_tickets(scheduler, 0, 1);

        {
            std::lock_guard<std::mutex> lock(gate_mutex);
            gate_open.store(true);
        }
        gate_cv.notify_all();

        // Feed a stream of pri=10 tasks until pri=0 finishes (bounded by EEVDF virtual deadline).
        int submitted_high = 0;
        while (!low_ran.load(std::memory_order_acquire) && submitted_high < 60) {
            const bool ok = scheduler.run_with_priority(10, [&]() {
                if (!low_ran.load(std::memory_order_acquire)) {
                    high_before_low.fetch_add(1, std::memory_order_relaxed);
                }
            });
            require_true(ok, "high-priority flood task should succeed");
            ++submitted_high;
        }

        require_true(blocker.get(), "blocker must finish");
        require_true(low_task.get(), "pri=0 task must complete without timing out");
        require_true(low_ran.load(), "pri=0 task must not starve under pri=10 flood");
        require_true(
                high_before_low.load() < 50,
                "pri=0 task starved too long before aging won EEVDF virtual deadline"
        );
    }

    // 3. Concurrency budget 1H + 2L: high-priority (pri >= 8) preempts saturated L lanes immediately.
    {
        baas::OcrPriorityScheduler scheduler(16, std::chrono::seconds(5), 1, 2);
        std::atomic<int> low_started{0};
        std::atomic<bool> release_low{false};
        std::mutex low_mutex;
        std::condition_variable low_cv;

        auto make_low = [&](int pri) {
            return std::async(std::launch::async, [&, pri]() {
                return scheduler.run_with_priority(pri, [&]() {
                    low_started.fetch_add(1, std::memory_order_release);
                    std::unique_lock<std::mutex> lock(low_mutex);
                    low_cv.wait(lock, [&]() { return release_low.load(); });
                });
            });
        };

        auto low1 = make_low(2);
        auto low2 = make_low(3);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (low_started.load(std::memory_order_acquire) < 2) {
            require_true(std::chrono::steady_clock::now() < deadline, "2L lanes did not start concurrently");
            std::this_thread::yield();
        }

        // A 3rd low-priority task must queue (never steal the reserved H lane).
        auto low3 = std::async(std::launch::async, [&]() {
            return scheduler.run_with_priority(5, []() {});
        });
        wait_for_tickets(scheduler, 0, 1);
        const auto saturated_state = scheduler.status();
        require_true(
                saturated_state.active_low == 2 && saturated_state.active_high == 0,
                "low tasks must occupy only 2L lanes and never take reserved H lane"
        );

        // A high-priority (pri=9) battle request runs IMMEDIATELY in the reserved H lane!
        std::atomic<bool> high_ran_while_low_blocked{false};
        const bool high_ok = scheduler.run_with_priority(9, [&]() {
            const auto st = scheduler.status();
            high_ran_while_low_blocked.store(
                    st.active_high == 1 && st.active_low == 2 && st.active_count == 3,
                    std::memory_order_release
            );
        });
        require_true(high_ok, "high-priority task must not block behind 2L low tasks");
        require_true(
                high_ran_while_low_blocked.load(),
                "high-priority task must occupy reserved H lane concurrently with 2L"
        );

        {
            std::lock_guard<std::mutex> lock(low_mutex);
            release_low.store(true);
        }
        low_cv.notify_all();
        require_true(low1.get() && low2.get() && low3.get(), "all 3 low tasks must finish cleanly");
    }
}

void check_server_shm_reuse_resize_pin_and_pri(
        const std::string& url,
        const std::string& token,
        const cv::Mat& source
)
{
    httplib::Client http(url);
    http.set_read_timeout(5, 0);
    const std::string client_name = "test_client_abcdef123456";
    const httplib::Headers owner_headers = {
        {"Authorization", "Bearer " + token},
        {"X-BAAS-Client", client_name}
    };
    const httplib::Headers other_headers = {
        {"Authorization", "Bearer " + token},
        {"X-BAAS-Client", "other_client_00000000000"}
    };
    const int pid = current_pid();

    std::string slot_name = "b_reuse_resize_test_0";
#ifndef _WIN32
    slot_name.insert(0, "/");
#endif

    const std::size_t small_size = source.total() * 3;
    const std::size_t large_size = small_size + 4096;

    // 1. Create initial slot.
    {
        const Json req = {{"shared_memory_name", slot_name}, {"size", small_size}, {"client_pid", pid}};
        const auto res = http.Post("/create_shared_memory", owner_headers, req.dump(), "application/json");
        require_true(res && res->status == 200, "initial /create_shared_memory must return 200");
    }

    // 2. Idempotent reuse by same (X-BAAS-Client, client_pid) with <= capacity must return 200 (not 400!).
    {
        const Json req = {{"shared_memory_name", slot_name}, {"size", small_size}, {"client_pid", pid}};
        const auto res = http.Post("/create_shared_memory", owner_headers, req.dump(), "application/json");
        require_true(res && res->status == 200, "idempotent reuse of SHM slot must return 200");
    }

    // 3. Different client requesting the same slot must still be rejected with 400.
    {
        const Json req = {{"shared_memory_name", slot_name}, {"size", small_size}, {"client_pid", pid}};
        const auto res = http.Post("/create_shared_memory", other_headers, req.dump(), "application/json");
        require_true(res && res->status == 400, "different owner must be rejected on existing SHM slot");
    }

#ifdef _WIN32
    // 3b. P1-1 regression: on Windows, resizing while client holds an open handle must return
    // 409 OCR_IN_USE AND preserve the live slot so fallback OCR on the old slot still succeeds.
    {
        baas::shm_core live_mapped(slot_name, 0);
        require_true(live_mapped.size >= small_size, "initial SHM mapping must fit source image");
        cv::Mat dst(source.rows, source.cols, CV_8UC3, live_mapped.get_data());
        source.copyTo(dst);

        const Json resize_req = {{"shared_memory_name", slot_name}, {"size", large_size}, {"client_pid", pid}};
        const auto resize_res = http.Post("/create_shared_memory", owner_headers, resize_req.dump(), "application/json");
        require_true(resize_res && resize_res->status == 409, "Windows resize with open client handle must return 409");
        require_true(
                Json::parse(resize_res->body).at("error_code") == "OCR_IN_USE",
                "Windows resize conflict must return OCR_IN_USE"
        );

        const Json fallback_infer = {
            {"language", "en-us"},
            {"candidates", ""},
            {"image", {
                {"pass_method", 0},
                {"resolution", {source.cols, source.rows}},
                {"shared_memory_name", slot_name}
            }}
        };
        const auto infer_res = http.Post("/ocr_for_single_line", owner_headers, fallback_infer.dump(), "application/json");
        require_true(
                infer_res && infer_res->status == 200 &&
                Json::parse(infer_res->body).at("text").get<std::string>() == "I love Aris",
                "existing SHM slot must stay usable after failed 409 resize"
        );

        const httplib::Headers auth_only = {{"Authorization", "Bearer " + token}};
        const auto rel_model = http.Post(
                "/release_model",
                auth_only,
                Json{{"language", {"en-us"}}}.dump(),
                "application/json"
        );
        require_true(
                rel_model && rel_model->status == 409 &&
                Json::parse(rel_model->body).at("error_code") == "OCR_IN_USE",
                "client lease must remain active after failed 409 resize"
        );
        live_mapped.safe_release();
    }
#endif

    // 4. Safe resize by same (X-BAAS-Client, client_pid) to larger size must return 200.
    {
        const Json req = {{"shared_memory_name", slot_name}, {"size", large_size}, {"client_pid", pid}};
        const auto res = http.Post("/create_shared_memory", owner_headers, req.dump(), "application/json");
        require_true(res && res->status == 200, "safe resize of SHM slot must return 200");

        baas::shm_core mapped(slot_name, 0);
        require_true(mapped.size >= large_size, "resized SHM mapping must have new larger capacity");
        cv::Mat dst(source.rows, source.cols, CV_8UC3, mapped.get_data());
        source.copyTo(dst);

        // Verify explicit JSON pri (including clamped values) works on resized SHM.
        for (const int pri : {-3, 0, 5, 10, 25}) {
            const Json infer_req = {
                {"language", "en-us"},
                {"candidates", ""},
                {"pri", pri},
                {"image", {
                    {"pass_method", 0},
                    {"resolution", {source.cols, source.rows}},
                    {"shared_memory_name", slot_name}
                }}
            };
            const auto infer_res = http.Post(
                    "/ocr_for_single_line",
                    owner_headers,
                    infer_req.dump(),
                    "application/json"
            );
            require_true(infer_res && infer_res->status == 200, "pri inference on resized SHM must return 200");
            const auto parsed = Json::parse(infer_res->body);
            require_true(parsed.at("text").get<std::string>() == "I love Aris", "resized SHM OCR mismatch");
        }
        mapped.safe_release();
    }

    // 5. Concurrent inference + /release_shared_memory race: server RAII pin must prevent UAF/crash.
    {
        baas::shm_core mapped(slot_name, 0);
        cv::Mat dst(source.rows, source.cols, CV_8UC3, mapped.get_data());
        source.copyTo(dst);

        const Json infer_req = {
            {"language", "en-us"},
            {"candidates", ""},
            {"pri", 8},
            {"image", {
                {"pass_method", 0},
                {"resolution", {source.cols, source.rows}},
                {"shared_memory_name", slot_name}
            }}
        };
        const std::string infer_payload = infer_req.dump();

        std::vector<std::future<int>> workers;
        for (int i = 0; i < 4; ++i) {
            workers.push_back(std::async(std::launch::async, [&, i]() {
                httplib::Client worker_http(url);
                worker_http.set_read_timeout(5, 0);
                if (i == 2) {
                    // Release the slot mid-flight while sibling threads run OCR on the same SHM name.
                    const Json rel = {{"name", slot_name}};
                    const auto res = worker_http.Post(
                            "/release_shared_memory",
                            owner_headers,
                            rel.dump(),
                            "application/json"
                    );
                    return res ? res->status : 0;
                }
                const auto res = worker_http.Post(
                        "/ocr_for_single_line",
                        owner_headers,
                        infer_payload,
                        "application/json"
                );
                return res ? res->status : 0;
            }));
        }

        for (auto& w : workers) {
            const int status = w.get();
            // Every worker must get a clean HTTP 200 (pinned before release) or 400 (arrived after release).
            require_true(status == 200 || status == 400, "unexpected status during concurrent SHM release");
        }
        mapped.safe_release();

        // Health endpoint must remain immediately responsive after concurrent release stress.
        const auto health_res = http.Get("/health", owner_headers);
        require_true(health_res && health_res->status == 200, "server /health must stay responsive");
    }
}

void check_server_concurrent_release_vs_anonymous_inference(
        const std::string& url,
        const std::string& token,
        const std::filesystem::path& image_path
)
{
    const httplib::Headers auth_headers = {{"Authorization", "Bearer " + token}};
    {
        httplib::Client http(url);
        http.set_read_timeout(5, 0);
        const auto init_res = http.Post(
                "/init_model",
                auth_headers,
                Json{{"language", {"en-us"}}}.dump(),
                "application/json"
        );
        require_true(init_res && init_res->status == 200, "init en-us before concurrent release stress");
    }

    const std::string infer_payload = Json{
        {"language", "en-us"},
        {"candidates", ""},
        {"image", {
            {"pass_method", 2},
            {"local_path", baas::path_to_utf8(image_path)}
        }}
    }.dump();

    std::atomic<bool> stop_control{false};
    std::atomic<int> infer_ok_count{0};
    std::atomic<int> silent_empty_count{0};
    std::atomic<int> bad_status_count{0};

    auto controller = std::async(std::launch::async, [&]() {
        httplib::Client ctrl_http(url);
        ctrl_http.set_read_timeout(5, 0);
        const std::string lang_payload = Json{{"language", {"en-us"}}}.dump();
        while (!stop_control.load(std::memory_order_acquire) &&
               infer_ok_count.load(std::memory_order_acquire) < 2) {
            std::this_thread::yield();
        }
        int step = 0;
        while (!stop_control.load(std::memory_order_acquire)) {
            const auto res = (step % 2 == 0)
                    ? ctrl_http.Post("/release_model", auth_headers, lang_payload, "application/json")
                    : ctrl_http.Get("/release_all", auth_headers);
            if (res) {
                if (res->status != 200 && res->status != 409) {
                    bad_status_count.fetch_add(1, std::memory_order_relaxed);
                }
                if (res->status == 200) {
                    (void)ctrl_http.Post("/init_model", auth_headers, lang_payload, "application/json");
                }
            }
            ++step;
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    });

    std::vector<std::future<void>> infer_workers;
    for (int t = 0; t < 4; ++t) {
        infer_workers.push_back(std::async(std::launch::async, [&]() {
            httplib::Client worker_http(url);
            worker_http.set_read_timeout(5, 0);
            for (int iter = 0; iter < 20; ++iter) {
                const auto res = worker_http.Post(
                        "/ocr_for_single_line",
                        auth_headers,
                        infer_payload,
                        "application/json"
                );
                if (!res) {
                    bad_status_count.fetch_add(1, std::memory_order_relaxed);
                    continue;
                }
                if (res->status == 200) {
                    const auto parsed = Json::parse(res->body);
                    const auto text = parsed.at("text").get<std::string>();
                    if (text != "I love Aris") {
                        silent_empty_count.fetch_add(1, std::memory_order_relaxed);
                    } else {
                        infer_ok_count.fetch_add(1, std::memory_order_relaxed);
                    }
                } else if (res->status != 400 && res->status != 503) {
                    bad_status_count.fetch_add(1, std::memory_order_relaxed);
                }
            }
        }));
    }

    for (auto& w : infer_workers) {
        w.get();
    }
    stop_control.store(true, std::memory_order_release);
    controller.get();

    require_true(
            silent_empty_count.load() == 0,
            "concurrent /release_model or /release_all must NEVER cause silent HTTP 200 empty OCR"
    );
    require_true(
            bad_status_count.load() == 0,
            "unexpected HTTP status during concurrent release vs anonymous inference"
    );
    require_true(
            infer_ok_count.load() > 0,
            "at least some anonymous inferences must succeed during concurrent release test"
    );
}

void check_server_live_health_cpu_fallback(
        const std::string& url,
        const std::string& token
)
{
    httplib::Client http(url);
    http.set_read_timeout(5, 0);
    const httplib::Headers auth_headers = {{"Authorization", "Bearer " + token}};

    const auto rel_all = http.Get("/release_all", auth_headers);
    require_true(rel_all && rel_all->status == 200, "release_all before live /health fallback test");

    const auto before_res = http.Get("/health", auth_headers);
    require_true(before_res && before_res->status == 200, "initial /health before fallback");
    const auto before_json = Json::parse(before_res->body);
    require_true(before_json.at("degraded_from").is_null(), "degraded_from must start null");
    require_true(before_json.at("degraded_reason").is_null(), "degraded_reason must start null");

    // Simulate engine-side / lazy GPU->CPU fallback directly in BAASOCR without calling /init_model.
    const auto init_codes = baas::BAASOCR::shared().init({"en-us"}, 0);
    require_true(init_codes.size() == 1 && init_codes[0] == 1, "direct BAASOCR::init(gpu_id=0) must succeed via fallback or CUDA");

    const auto after_res = http.Get("/health", auth_headers);
    require_true(after_res && after_res->status == 200, "/health after fallback");
    const auto after_json = Json::parse(after_res->body);
    std::string live_reason;
    const bool engine_degraded = baas::BAASOCR::shared().any_degraded_to_cpu(live_reason);
#ifndef __CUDA__
    require_true(engine_degraded, "CPU-only build with gpu_id=0 must report degradation");
#endif
    if (engine_degraded) {
        require_true(after_json.at("provider") == "cpu", "live /health must report provider=cpu on fallback");
        require_true(after_json.at("degraded_from") == "cuda", "live /health must report degraded_from=cuda");
        require_true(
                after_json.at("degraded_reason").is_string() &&
                after_json.at("degraded_reason").get<std::string>() == live_reason &&
                !live_reason.empty(),
                "live /health must expose exact non-empty degraded_reason"
        );
    }

    require_true(baas::BAASOCR::shared().release("en-us"), "release fallback language");
    const auto cleared_res = http.Get("/health", auth_headers);
    require_true(cleared_res && cleared_res->status == 200, "/health after releasing degraded language");
    const auto cleared_json = Json::parse(cleared_res->body);
    require_true(cleared_json.at("degraded_from").is_null(), "degraded_from must clear live after release");
    require_true(cleared_json.at("degraded_reason").is_null(), "degraded_reason must clear live after release");
}

void check_remote_client_503_backoff_and_disconnect_slot_replacement(
        const std::string& commit_hash,
        const cv::Mat& sample_image
)
{
    const std::string token(64, 'c');
    const std::string client_id(24, 'd');

    struct MockMapping {
        MockMapping(const std::string& n, std::size_t bytes)
            : block(n, bytes, nullptr, true)
        {
        }
        ~MockMapping()
        {
            block.safe_release();
        }
        baas::shm_core block;
    };

    std::mutex mock_mutex;
    std::map<std::string, std::shared_ptr<MockMapping>> mock_mappings;
    std::atomic<int> mode{0}; // 0 = normal 200, 1 = transient 503 x2 then 200, 2 = always 503, 3 = slow timeout
    std::atomic<bool> stall_create{false};
    std::atomic<bool> fail_release{false};
    std::atomic<int> infer_calls{0};
    std::atomic<int> create_shm_calls{0};

    httplib::Server mock;
    mock.Get("/health", [&](const httplib::Request&, httplib::Response& res) {
        const Json body = {
            {"pid", current_pid()},
            {"instance_id", "mock"},
            {"generation", "g1"},
            {"status", "ok"},
            {"protocol_version", 1},
            {"commit", commit_hash},
            {"capabilities", {"ocr.serve.v1", "ocr.http.v1", "ocr.health.v1", "ocr.priority.v1",
                              "ocr.shm.v1", "ocr.auth_token.v1"}}
        };
        res.set_content(body.dump(), "application/json");
    });
    mock.Post("/create_shared_memory", [&](const httplib::Request& req, httplib::Response& res) {
        if (stall_create.load(std::memory_order_acquire)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1500));
        }
        const auto body = Json::parse(req.body);
        const auto name = body.at("shared_memory_name").get<std::string>();
        const auto size = body.at("size").get<std::size_t>();
        std::lock_guard<std::mutex> lock(mock_mutex);
        mock_mappings[name] = std::make_shared<MockMapping>(name, size);
        create_shm_calls.fetch_add(1, std::memory_order_relaxed);
        res.set_content("Success.", "text/plain");
    });
    mock.Post("/release_shared_memory", [&](const httplib::Request& req, httplib::Response& res) {
        if (fail_release.load(std::memory_order_acquire)) {
            res.status = 500;
            res.set_content(Json{{"error_code", "OCR_FAILURE"}}.dump(), "application/json");
            return;
        }
        const auto body = Json::parse(req.body);
        const auto name = body.value("name", body.value("shared_memory_name", ""));
        std::lock_guard<std::mutex> lock(mock_mutex);
        mock_mappings.erase(name);
        res.set_content("Success.", "text/plain");
    });
    mock.Post("/ocr_for_single_line", [&](const httplib::Request&, httplib::Response& res) {
        const int call_no = infer_calls.fetch_add(1, std::memory_order_relaxed);
        const int cur_mode = mode.load(std::memory_order_acquire);
        if (cur_mode == 1 && call_no < 2) {
            res.status = 503;
            res.set_content(
                    Json{{"error_code", "OCR_QUEUE_OVERLOADED"}, {"retry_after_ms", 40}}.dump(),
                    "application/json"
            );
            return;
        }
        if (cur_mode == 2) {
            res.status = 503;
            res.set_content(
                    Json{{"error_code", "OCR_QUEUE_OVERLOADED"}, {"retry_after_ms", 25}}.dump(),
                    "application/json"
            );
            return;
        }
        if (cur_mode == 3) {
            // Exceed the client's 150ms read timeout to force transport-level timeout (!response).
            std::this_thread::sleep_for(std::chrono::milliseconds(350));
        }
        res.status = 200;
        res.set_content(
                Json{{"text", "I love Aris"}, {"char_scores", {0.99f}}, {"ocr_time", 1.0}}.dump(),
                "application/json"
        );
    });

    const int port = mock.bind_to_any_port("127.0.0.1");
    require_true(port > 0, "mock server failed to bind");
    std::thread server_thread([&]() { mock.listen_after_bind(); });
    mock.wait_until_ready();

    try {
        baas::RemoteOcrClientOptions opts;
        opts.infer_read_timeout_ms = 150;
        opts.init_read_timeout_ms = 2000;
        opts.max_503_retries = 2;
        opts.max_retry_after_ms = 200;

        baas::RemoteOcrClient client(
                "http://127.0.0.1:" + std::to_string(port),
                token,
                client_id,
                nullptr,
                opts
        );
        const auto initial_slots = client.active_slot_names();
        require_true(initial_slots.size() == 4, "client must initialize 4 slots");
        const int initial_creates = create_shm_calls.load();

        // Scenario A1: Transient 503 x2 -> backs off using retry_after_ms, succeeds WITHOUT retiring slot.
        mode.store(1, std::memory_order_release);
        infer_calls.store(0, std::memory_order_release);
        const auto t0 = std::chrono::steady_clock::now();
        const auto line = client.ocr_for_single_line("en-us", sample_image, "");
        const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - t0
        ).count();
        require_true(line.text == "I love Aris", "503 retry must succeed on 3rd attempt");
        require_true(infer_calls.load() == 3, "503 backoff must retry exactly twice before succeeding");
        require_true(elapsed_ms >= 50, "503 backoff must wait retry_after_ms between retries");
        require_true(client.retired_slot_count() == 0, "503 must NOT retire any SHM slot");
        require_true(client.active_slot_names() == initial_slots, "503 must keep identical SHM slot names");
        require_true(create_shm_calls.load() == initial_creates, "503 must not allocate replacement slots");

        // Scenario A2: Persistent 503 -> exhausts retries and throws HTTP 503 WITHOUT retiring slot.
        mode.store(2, std::memory_order_release);
        bool threw_503 = false;
        try {
            (void)client.ocr_for_single_line("en-us", sample_image, "");
        } catch (const std::runtime_error& err) {
            threw_503 = std::string(err.what()).find("503") != std::string::npos;
        }
        require_true(threw_503, "persistent 503 must propagate HTTP 503 error");
        require_true(client.retired_slot_count() == 0, "persistent 503 must still NOT retire slots");
        require_true(client.active_slot_names() == initial_slots, "slot names must stay intact after 503");

        // Scenario B1 (P1-6 regression): Fast lazy ~Lease() retirement without blocking on allocate_slot(),
        // plus recording and retrying failed /release_shared_memory calls to prevent 64-slot server leaks.
        mode.store(3, std::memory_order_release);
        stall_create.store(true, std::memory_order_release);
        fail_release.store(true, std::memory_order_release);
        {
            const auto timeout_start = std::chrono::steady_clock::now();
            bool threw_fast = false;
            try {
                (void)client.ocr_for_single_line("en-us", sample_image, "");
            } catch (const std::runtime_error&) {
                threw_fast = true;
            }
            const auto timeout_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - timeout_start
            ).count();
            require_true(threw_fast, "timed-out inference must throw transport error");
            require_true(
                    timeout_ms < 1000,
                    "~Lease() must retire slot lazily without blocking on stalled /create_shared_memory"
            );
            require_true(
                    create_shm_calls.load() == initial_creates,
                    "~Lease() must NOT synchronously call /create_shared_memory"
            );
            require_true(client.retired_slot_count() == 1, "first timeout must retire 1 slot");
            require_true(client.active_slot_names().size() == 3, "lazy retirement leaves 3 active slots");
            require_true(
                    client.pending_release_count() == 1,
                    "failed /release_shared_memory must be queued for retry"
            );
        }

        // Recover server and verify queued failed release is retried and cleaned up on next call.
        mode.store(0, std::memory_order_release);
        stall_create.store(false, std::memory_order_release);
        fail_release.store(false, std::memory_order_release);
        {
            const auto ok_line = client.ocr_for_single_line("en-us", sample_image, "");
            require_true(ok_line.text == "I love Aris", "recovery call must succeed");
            require_true(
                    client.pending_release_count() == 0,
                    "pending /release_shared_memory queue must drain after recovery"
            );
            std::lock_guard<std::mutex> lock(mock_mutex);
            require_true(
                    mock_mappings.size() == client.active_slot_names().size(),
                    "retried /release_shared_memory must prevent leaked server mappings"
            );
        }

        // Scenario B2: 5 consecutive transport timeouts (!response) -- more than the 4 initial slots!
        // Each timeout retires lazily; on-demand Lease() allocates fresh monotonically-numbered slots.
        mode.store(3, std::memory_order_release);
        for (int attempt = 0; attempt < 5; ++attempt) {
            bool threw_transport = false;
            try {
                (void)client.ocr_for_single_line("en-us", sample_image, "");
            } catch (const std::runtime_error&) {
                threw_transport = true;
            }
            require_true(threw_transport, "timed-out inference must throw transport error");
        }
        require_true(
                client.retired_slot_count() >= 6,
                "1 + 5 transport timeouts must retire at least 6 stale slots"
        );

        // After server recovers, client must lazily allocate fresh replacement slots on demand and succeed!
        mode.store(0, std::memory_order_release);
        const auto recovered = client.ocr_for_single_line("en-us", sample_image, "");
        require_true(recovered.text == "I love Aris", "client must recover cleanly after slot retirements");
        const auto replaced_slots = client.active_slot_names();
        require_true(!replaced_slots.empty(), "lazy recovery must allocate at least one fresh slot");
        require_true(
                replaced_slots != initial_slots,
                "replacement slots must have fresh monotonically-numbered names"
        );
        const std::set<std::string> initial_set(initial_slots.begin(), initial_slots.end());
        std::size_t fresh_count = 0;
        for (const auto& name : replaced_slots) {
            if (!initial_set.contains(name)) {
                ++fresh_count;
            }
        }
        require_true(fresh_count >= 1, "at least one fresh replacement slot name must be active");
    } catch (...) {
        mock.stop();
        server_thread.join();
        throw;
    }

    mock.stop();
    server_thread.join();
    std::lock_guard<std::mutex> lock(mock_mutex);
    mock_mappings.clear();
}

} // namespace

int main()
{
    try {
        check_fair_queue();
        check_default_timeout();
        check_stop_wakes_waiters();
        check_priority_0_to_10_and_no_starvation();

        baas::OcrServerConfig config;
        config.project_dir = baas::RuntimePaths::resolve_project_dir({});
        config.token = std::string(64, 'a');
        baas::OcrServer server(config);
        const int port = server.start();
        const auto url = "http://127.0.0.1:" + std::to_string(port);
        const auto commit_hash = server.health().at("commit").get<std::string>();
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

        check_server_shm_reuse_resize_pin_and_pri(url, config.token, source);
        check_server_concurrent_release_vs_anonymous_inference(url, config.token, dir / "en-us.png");
        check_server_live_health_cpu_fallback(url, config.token);
        server.stop();

        check_remote_client_503_backoff_and_disconnect_slot_replacement(commit_hash, source);

        std::cout << "RemoteOcrClientTest PASSED all checks." << std::endl;
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << std::endl;
        return 1;
    }
}
