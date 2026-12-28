#include "inference/OrtSessionRunner.h"
#include "ocr/BAASOCR.h"
#include "ocr/OcrUtils.h"
#include "ocr/SharedModelCache.h"
#include "yolo/BAAS_yolo.h"

#if defined(BAAS_CPP_BAAS_H_) || defined(BAAS_BAAS_H_)
#error "Inference/OCR/YOLO headers must never transitively include BAAS.h!"
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <limits>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <opencv2/imgproc.hpp>

#include "BAASExceptions.h"
#include "BAASGlobals.h"
#include "ThreadPool.h"
#include "config/BAASStaticConfig.h"

using baas::BAAS_Yolo_v8;
using baas::BAASOCR;
using baas::BAASStaticConfig;
using baas::DbNet;
using baas::OcrResult;
using baas::OrtRunConfig;
using baas::OrtSessionRunner;
using baas::PathError;
using baas::RuntimeError;
using baas::SharedModelCache;
using baas::TextBlock;
using baas::TextBox;
using baas::TextLine;
using baas::ValueError;
using baas::yolo_d;
using baas::yolo_model_type;
using baas::yolo_res;

namespace {

void require_true(
        bool cond,
        const std::string& msg
)
{
    if (!cond) {
        throw std::runtime_error("OcrYoloTest assertion failed: " + msg);
    }
}

struct FakeModel {
    std::string name;
    std::atomic<int>* destructor_counter = nullptr;

    FakeModel(
            std::string n,
            std::atomic<int>* counter
    )
        : name(std::move(n)),
          destructor_counter(counter)
    {
    }

    ~FakeModel()
    {
        if (destructor_counter != nullptr) {
            destructor_counter->fetch_add(1, std::memory_order_relaxed);
        }
    }
};

void test_shared_model_cache_dedup_and_concurrency()
{
    SharedModelCache<FakeModel> cache;
    std::atomic<int> construct_count{0};
    std::atomic<int> destroy_count{0};

    auto [first, created_first] = cache.get_or_create("det_v4.onnx", [&]() {
        construct_count.fetch_add(1, std::memory_order_relaxed);
        return std::make_shared<FakeModel>("det_v4.onnx", &destroy_count);
    });
    require_true(created_first, "first get_or_create should report created=true");
    require_true(cache.size() == 1, "cache size should be 1");

    auto [second, created_second] = cache.get_or_create("det_v4.onnx", [&]() {
        construct_count.fetch_add(1, std::memory_order_relaxed);
        return std::make_shared<FakeModel>("det_v4.onnx", &destroy_count);
    });
    require_true(!created_second, "second get_or_create on same key must deduplicate");
    require_true(first.get() == second.get(), "deduplicated shared_ptr must point to same instance");
    require_true(construct_count.load() == 1, "factory must run only once per unique key");

    // External holders first & second still exist -> try_release must refuse.
    require_true(!cache.try_release("det_v4.onnx"), "try_release must return false while external holders exist");
    second.reset();
    require_true(!cache.try_release("det_v4.onnx"), "try_release must still return false while 1 external holder exists");
    std::weak_ptr<FakeModel> observer = first;
    first.reset();
    require_true(observer.expired(), "weak_ptr cache must allow immediate destruction when last holder resets");
    require_true(destroy_count.load() == 1, "model must be destroyed immediately when last external holder resets");
    require_true(!cache.contains("det_v4.onnx"), "contains() must return false once cached weak_ptr expires");
    require_true(cache.try_release("det_v4.onnx"), "try_release must prune expired entry after all external holders reset");
    require_true(cache.size() == 0, "cache size should be 0 after pruning");

    // Failed factory must not insert a broken entry.
    bool factory_threw = false;
    try {
        (void)cache.get_or_create("bad.onnx", []() -> std::shared_ptr<FakeModel> {
            throw PathError("missing model");
        });
    } catch (const PathError&) {
        factory_threw = true;
    }
    require_true(factory_threw, "throwing factory must propagate exception");
    require_true(!cache.contains("bad.onnx"), "failed factory must not pollute cache");

    // 12-thread concurrent get_or_create + release stress test.
    std::atomic<int> concurrent_creations{0};
    std::vector<std::thread> workers;
    workers.reserve(12);
    for (int t = 0; t < 12; ++t) {
        workers.emplace_back([&, t]() {
            for (int iter = 0; iter < 50; ++iter) {
                const std::string key = "model_" + std::to_string((t + iter) % 4);
                auto [ptr, created] = cache.get_or_create(key, [&]() {
                    concurrent_creations.fetch_add(1, std::memory_order_relaxed);
                    return std::make_shared<FakeModel>(key, nullptr);
                });
                require_true(ptr != nullptr && ptr->name == key, "concurrent cache returned mismatched model");
                ptr.reset();
                if (iter % 7 == 0) {
                    (void)cache.try_release(key);
                }
            }
        });
    }
    for (auto& w : workers) {
        w.join();
    }
    require_true(cache.try_release_all() == 0, "try_release_all must clear all unreferenced models");
    require_true(concurrent_creations.load() >= 4, "concurrent stress test must construct models");
}

void test_thread_pool_and_shared_model_cache_release()
{
    baas::ThreadPool pool(4);
    pool.init();

    SharedModelCache<FakeModel> cache;
    std::atomic<int> destroy_count{0};
    std::vector<std::weak_ptr<FakeModel>> observers;
    observers.reserve(8);

    {
        std::vector<std::shared_ptr<FakeModel>> active_models;
        std::vector<std::future<void>> init_tasks;
        for (int i = 0; i < 8; ++i) {
            const std::string key = "pooled_model_" + std::to_string(i);
            auto [model, created] = cache.get_or_create(key, [&]() {
                return std::make_shared<FakeModel>(key, &destroy_count);
            });
            require_true(created, "fresh pooled model key must create new instance");
            observers.emplace_back(model);
            active_models.push_back(model);

            if (i < 4) {
                std::weak_ptr<FakeModel> weak_model = model;
                init_tasks.push_back(pool.submit([weak_model]() {
                    if (auto locked = weak_model.lock()) {
                        require_true(!locked->name.empty(), "locked model must be valid");
                    }
                }));
            } else {
                // Even if a caller submits a strong shared_ptr capture, ThreadPool must release it on completion.
                init_tasks.push_back(pool.submit([model]() {
                    require_true(!model->name.empty(), "captured model must be valid");
                }));
            }
        }
        for (auto& task : init_tasks) {
            task.get();
        }
        active_models.clear();
    }

    // Pool stays running and idle; every model must already be destroyed and cache must prune cleanly to 0.
    for (const auto& obs : observers) {
        require_true(obs.expired(), "model must not stay pinned by idle ThreadPool workers");
    }
    require_true(destroy_count.load() == 8, "all 8 pooled models must be destroyed before pool shutdown");
    require_true(cache.try_release_all() == 0, "try_release_all must prune all expired weak entries");
    require_true(cache.size() == 0, "cache size must reach 0 while ThreadPool remains idle");

    pool.shutdown();
}

void test_utf8_unique_characters()
{
    std::vector<std::string> out = {"stale"};
    BAASOCR::string_unique_utf8_characters("", out);
    require_true(out.empty(), "empty input must clear output vector");

    // Mixed ASCII, 2-byte Cyrillic/Latin, 3-byte CJK, 4-byte emoji, with duplicates.
    const std::string sample = "9019éЖ总力战総力戦블루🎯总9é🎯";
    BAASOCR::string_unique_utf8_characters(sample, out);

    std::vector<std::string> expected = {
            "0", "1", "9", "é", "Ж", "力", "战", "总", "戦", "総", "루", "블", "🎯"
    };
    std::sort(expected.begin(), expected.end());
    require_true(out == expected, "UTF-8 unique codepoints mismatch");

    // Malformed UTF-8 bytes embedded between valid ASCII must not throw or corrupt valid codepoints.
    std::string malformed = "A";
    malformed.push_back(static_cast<char>(0xFF));
    malformed.push_back(static_cast<char>(0xC2)); // truncated 2-byte lead without continuation
    malformed += "B";
    BAASOCR::string_unique_utf8_characters(malformed, out);
    const std::vector<std::string> expected_malformed = {"A", "B"};
    require_true(out == expected_malformed, "malformed UTF-8 bytes should be safely skipped");
}

void test_ocr_instance_thread_safety_and_json()
{
    BAASOCR engine;
    require_true(!engine.language_inited("zh-cn"), "uninitialized language must return false");
    require_true(!engine.release("zh-cn"), "releasing uninitialized language must return false");

    // Concurrent readers & runtime settings updates on BAASOCR must be race-free.
    std::vector<std::thread> threads;
    for (int i = 0; i < 6; ++i) {
        threads.emplace_back([&, i]() {
            for (int k = 0; k < 30; ++k) {
                if (i == 0 && k % 10 == 0) {
                    baas::BAASOcrRuntimeSettings cfg;
                    cfg.num_thread = 6;
                    cfg.enable_cpu_memory_arena = true;
                    engine.set_runtime_settings(cfg);
                } else {
                    (void)engine.language_inited("en-us");
                    (void)engine.is_valid_language("ja-jp");
                }
            }
        });
    }
    for (auto& th : threads) {
        th.join();
    }
    engine.shutdown();

    OcrResult res;
    res.dbNetTime = 1.5;
    res.detectTime = 4.25;
    res.strRes = "123\n";
    TextBlock blk;
    blk.boxPoint = {{1, 2}, {10, 2}, {10, 12}, {1, 12}};
    blk.boxScore = 0.95f;
    blk.angleIndex = 0;
    blk.angleScore = 0.99f;
    blk.angleTime = 0.8;
    blk.text = "123";
    blk.charScores = {0.9f, 0.8f, 0.95f};
    blk.crnnTime = 1.9;
    res.textBlocks.push_back(blk);

    nlohmann::json j_all;
    BAASOCR::ocrResult2json(res, j_all, 0b111);
    require_true(j_all["str_res"] == "123\n", "ocrResult2json str_res mismatch");
    require_true(j_all["text_list"].size() == 1, "ocrResult2json text_list count mismatch");
    require_true(j_all["text_list"][0].contains("angle_net"), "bit 0b001 should include angle_net");
    require_true(j_all["text_list"][0].contains("char_scores"), "bit 0b010 should include char_scores");
    require_true(j_all["text_list"][0].contains("position"), "bit 0b100 should include position");

    nlohmann::json j_min;
    BAASOCR::ocrResult2json(res, j_min, 0);
    require_true(!j_min["text_list"][0].contains("angle_net"), "options=0 must omit angle_net");
    require_true(!j_min["text_list"][0].contains("char_scores"), "options=0 must omit char_scores");
    require_true(!j_min["text_list"][0].contains("position"), "options=0 must omit position");
}

void test_ctc_boundaries()
{
    const std::vector<std::string> keys{"#", "A", "B", " "};
    const std::vector<float> scores{
            0.1f, 0.8f, 0.1f, 0.0f,
            0.0f, 0.9f, 0.1f, 0.0f,
            0.8f, 0.1f, 0.1f, 0.0f,
            0.0f, 0.7f, 0.3f, 0.0f,
            0.0f, 0.1f, 0.2f, 0.7f
    };
    const auto full = baas::decode_ctc_scores(scores, 4, keys, {});
    require_true(
            full.text == "AA " && full.charScores == std::vector<float>{0.8f, 0.7f, 0.7f},
            "CTC must include the final column, collapse runs and reset on blank"
    );
    const std::array<std::size_t, 3> restricted{0, 1, 2};
    const auto subset = baas::decode_ctc_scores(scores, 4, keys, restricted);
    require_true(
            subset.text == "AAB" && subset.charScores.back() == 0.2f,
            "last candidate must participate in the final step"
    );
    const std::array<float, 4> tie{0.0f, 0.5f, 0.5f, 0.0f};
    const std::array<std::size_t, 3> reversed{0, 2, 1};
    require_true(baas::decode_ctc_scores(tie, 4, keys, reversed).text == "B", "candidate tie order");
    const std::array<std::size_t, 1> blank{0};
    require_true(baas::decode_ctc_scores(scores, 4, keys, blank).text.empty(), "blank-only CTC");
    require_true(baas::decode_ctc_scores({}, 4, keys, {}).text.empty(), "empty CTC");
    const std::array<std::size_t, 2> invalid{0, 4};
    for (const auto width : {0U, 3U, 4U}) {
        bool rejected = false;
        try {
            (void)baas::decode_ctc_scores(scores, width, keys, invalid);
        } catch (const ValueError&) {
            rejected = true;
        }
        require_true(rejected, "invalid CTC shape or candidate must fail before reading scores");
    }

    // Deterministic NaN / +Inf / -Inf argmax tests (MSVC vectorized std::max_element regression).
    const float qnan = std::numeric_limits<float>::quiet_NaN();
    const float pinf = std::numeric_limits<float>::infinity();
    const float ninf = -std::numeric_limits<float>::infinity();

    // 1. Leading qNaN in 5-class row (exact Stage 2 audit P2-1 reproducer).
    {
        const std::vector<std::string> keys5{"#", "A", "B", "C", " "};
        const std::vector<float> row_nan{qnan, 0.9f, 0.1f, 0.0f, 0.0f};
        const auto res = baas::decode_ctc_scores(row_nan, 5, keys5, {});
        require_true(
                res.text == "A" && res.charScores.size() == 1 && res.charScores[0] == 0.9f,
                "decode_ctc_scores must ignore leading qNaN and select finite peak"
        );
    }

    // 2. Wide SIMD-path rows (65 classes: 4*16 + 1 tail) with NaN, +Inf, -Inf, negative finite, and all-non-finite.
    {
        constexpr std::size_t kWide = 65;
        std::vector<std::string> wide_keys(kWide, "X");
        wide_keys[0] = "#";
        wide_keys[17] = "K";
        wide_keys[64] = "Z";

        std::vector<float> wide_scores(5 * kWide, ninf);
        // Step 0: qNaN at 0, +Inf at 3, finite max 0.75 at 17, tie 0.75 at 40 -> must pick first index 17 ("K").
        wide_scores[0] = qnan;
        wide_scores[3] = pinf;
        wide_scores[17] = 0.75f;
        wide_scores[40] = 0.75f;
        // Step 1: all non-finite (mix of qNaN, +Inf, -Inf) -> blank (0), resets previous.
        for (std::size_t c = 0; c < kWide; ++c) {
            wide_scores[kWide + c] = (c % 3 == 0) ? qnan : ((c % 3 == 1) ? pinf : ninf);
        }
        // Step 2: negative finite peak in scalar tail (index 64) amid qNaN/+Inf/-Inf -> picks "Z".
        wide_scores[2 * kWide + 0] = qnan;
        wide_scores[2 * kWide + 10] = pinf;
        wide_scores[2 * kWide + 20] = -10.0f;
        wide_scores[2 * kWide + 64] = -2.5f;
        // Step 3: exact duplicate "Z" -> collapsed by CTC.
        wide_scores[3 * kWide + 64] = -1.0f;
        // Step 4: finite peak at 17 again -> emitted because Step 2 changed previous.
        wide_scores[4 * kWide + 17] = 0.5f;

        const auto wide_res = baas::decode_ctc_scores(wide_scores, kWide, wide_keys, {});
        require_true(
                wide_res.text == "KZK" &&
                wide_res.charScores == std::vector<float>({0.75f, -2.5f, 0.5f}),
                "SIMD decode_ctc_scores must handle NaN/+Inf/-Inf, ties, negative finite, and tail cleanly"
        );
        for (const float sc : wide_res.charScores) {
            require_true(std::isfinite(sc), "decode_ctc_scores must never emit non-finite charScores");
        }

        // Candidate subset mode with NaN/+Inf/-Inf.
        const std::array<std::size_t, 4> cands{0, 3, 17, 64};
        const auto cand_res = baas::decode_ctc_scores(wide_scores, kWide, wide_keys, cands);
        require_true(
                cand_res.text == "KZK" &&
                cand_res.charScores == std::vector<float>({0.75f, -2.5f, 0.5f}),
                "candidate-mode decode_ctc_scores must ignore NaN/+Inf/-Inf and never emit non-finite scores"
        );
    }
}

void test_rotate_crop_image_equivalence_and_edge_cases()
{
    cv::Mat src(720, 1280, CV_8UC3);
    cv::RNG rng(20261228);
    rng.fill(src, cv::RNG::UNIFORM, 0, 256);
    const cv::Mat src_snapshot = src.clone();

    auto reference_rotate_crop = [](const cv::Mat& image_in, std::vector<cv::Point> points) -> cv::Mat {
        cv::Mat image = image_in.clone();
        const std::array<int, 4> xs = {points[0].x, points[1].x, points[2].x, points[3].x};
        const std::array<int, 4> ys = {points[0].y, points[1].y, points[2].y, points[3].y};
        const int left = *std::min_element(xs.begin(), xs.end());
        const int right = *std::max_element(xs.begin(), xs.end());
        const int top = *std::min_element(ys.begin(), ys.end());
        const int bottom = *std::max_element(ys.begin(), ys.end());
        cv::Mat imgCrop;
        image(cv::Rect(left, top, right - left, bottom - top)).copyTo(imgCrop);
        for (auto& pt : points) {
            pt.x -= left;
            pt.y -= top;
        }
        const double dx_w = static_cast<double>(points[0].x - points[1].x);
        const double dy_w = static_cast<double>(points[0].y - points[1].y);
        const double dx_h = static_cast<double>(points[0].x - points[3].x);
        const double dy_h = static_cast<double>(points[0].y - points[3].y);
        const int w = (std::max)(1, static_cast<int>(std::sqrt(dx_w * dx_w + dy_w * dy_w)));
        const int h = (std::max)(1, static_cast<int>(std::sqrt(dx_h * dx_h + dy_h * dy_h)));
        cv::Point2f ptsDst[4] = {
                {0.0f, 0.0f},
                {static_cast<float>(w), 0.0f},
                {static_cast<float>(w), static_cast<float>(h)},
                {0.0f, static_cast<float>(h)}
        };
        cv::Point2f ptsSrc[4] = {
                {static_cast<float>(points[0].x), static_cast<float>(points[0].y)},
                {static_cast<float>(points[1].x), static_cast<float>(points[1].y)},
                {static_cast<float>(points[2].x), static_cast<float>(points[2].y)},
                {static_cast<float>(points[3].x), static_cast<float>(points[3].y)}
        };
        const cv::Mat M = cv::getPerspectiveTransform(ptsSrc, ptsDst);
        cv::Mat part;
        cv::warpPerspective(imgCrop, part, M, cv::Size(w, h), cv::BORDER_REPLICATE);
        if (static_cast<float>(part.rows) >= static_cast<float>(part.cols) * 1.5f) {
            cv::Mat t;
            cv::transpose(part, t);
            cv::flip(t, t, 0);
            return t;
        }
        return part;
    };

    // 1. Bit-exact equivalence on axis-aligned, rotated, portrait-transposed, edge-touching, and 1px-border boxes.
    const std::vector<std::vector<cv::Point>> valid_boxes = {
            {{420, 310}, {620, 310}, {620, 342}, {420, 342}},
            {{420, 320}, {613, 268}, {621, 299}, {428, 351}},
            {{100, 100}, {130, 100}, {130, 220}, {100, 220}}, // portrait -> transposed
            {{0, 0}, {120, 0}, {120, 32}, {0, 32}},           // top-left edge
            {{1180, 680}, {1280, 680}, {1280, 720}, {1180, 720}}, // bottom-right edge
            {{500, 400}, {501, 400}, {501, 401}, {500, 401}}  // 1x1 tiny valid box
    };
    for (const auto& box : valid_boxes) {
        const cv::Mat actual = baas::getRotateCropImage(src, box);
        const cv::Mat expected = reference_rotate_crop(src, box);
        require_true(
                actual.size() == expected.size() && actual.type() == expected.type() &&
                cv::norm(actual, expected, cv::NORM_INF) == 0.0,
                "getRotateCropImage must be 100% bit-exact vs reference on valid boxes"
        );
    }

    // 2. Clamped OOB and degenerate boxes must never crash or throw cv::Exception.
    const std::vector<std::vector<cv::Point>> edge_boxes = {
            {{-20, -10}, {80, -10}, {80, 30}, {-20, 30}},
            {{1240, 700}, {1310, 700}, {1310, 740}, {1240, 740}},
            {{-50, -50}, {-10, -50}, {-10, -10}, {-50, -10}},
            {{1400, 800}, {1450, 800}, {1450, 840}, {1400, 840}},
            {{50, 50}, {50, 50}, {50, 50}, {50, 50}},           // 4 identical points
            {{10, 50}, {100, 50}, {100, 50}, {10, 50}},         // zero-height line
            {{1279, 10}, {1279, 10}, {1279, 90}, {1279, 90}}    // zero-width at far right edge
    };
    for (const auto& box : edge_boxes) {
        const cv::Mat out = baas::getRotateCropImage(src, box);
        require_true(!out.empty() && out.type() == CV_8UC3, "clamped/degenerate getRotateCropImage must return valid Mat");
    }

    // Tiny 1x1 source image must also succeed cleanly.
    const cv::Mat one_px(1, 1, CV_8UC3, cv::Scalar(11, 22, 33));
    const cv::Mat one_out = baas::getRotateCropImage(one_px, {{0, 0}, {0, 0}, {0, 0}, {0, 0}});
    require_true(one_out.rows == 1 && one_out.cols == 1 && one_out.at<cv::Vec3b>(0, 0) == cv::Vec3b(11, 22, 33),
                 "1x1 source getRotateCropImage must preserve single pixel");

    // Empty source or <4 vertices must throw ValueError.
    bool rejected_empty = false;
    try {
        (void)baas::getRotateCropImage(cv::Mat(), valid_boxes[0]);
    } catch (const ValueError&) {
        rejected_empty = true;
    }
    require_true(rejected_empty, "getRotateCropImage must reject empty Mat");

    bool rejected_short = false;
    try {
        (void)baas::getRotateCropImage(src, {{0, 0}, {10, 0}, {10, 10}});
    } catch (const ValueError&) {
        rejected_short = true;
    }
    require_true(rejected_short, "getRotateCropImage must reject <4 points");
    require_true(cv::norm(src, src_snapshot, cv::NORM_INF) == 0.0, "getRotateCropImage must not mutate src");
}

void test_image_tensor_equivalence()
{
    const std::array<float, 3> mean{0.485f * 255.0f, 0.456f * 255.0f, 0.406f * 255.0f};
    const std::array<float, 3> scale{1.0f / 0.229f / 255.0f, 1.0f / 0.224f / 255.0f, 1.0f / 0.225f / 255.0f};
    cv::RNG rng(20261216);
    cv::Mat storage(37, 263, CV_8UC3);
    rng.fill(storage, cv::RNG::UNIFORM, 0, 256);
    const auto src = storage(cv::Rect(1, 2, 257, 33));
    for (int x = 0; x < 256; ++x) {
        storage.at<cv::Vec3b>(2, x + 1) = cv::Vec3b(
                static_cast<unsigned char>(x),
                static_cast<unsigned char>(255 - x),
                static_cast<unsigned char>(x)
        );
    }
    std::vector<float> normalized;
    baas::normalize_ocr_input(src, mean, scale, normalized);
    require_true(normalized.size() == 3 * src.total(), "OCR CHW tensor size");
    for (int y = 0; y < src.rows; ++y) {
        for (int x = 0; x < src.cols; ++x) {
            for (int c = 0; c < 3; ++c) {
                const auto index = static_cast<std::size_t>(c) * src.total() +
                                   static_cast<std::size_t>(y) * static_cast<std::size_t>(src.cols) +
                                   static_cast<std::size_t>(x);
                const float v = static_cast<float>(src.at<cv::Vec3b>(y, x)[c]);
                const float expected = v * scale[static_cast<std::size_t>(c)] -
                                       mean[static_cast<std::size_t>(c)] * scale[static_cast<std::size_t>(c)];
                require_true(std::abs(normalized[index] - expected) <= 5e-7f, "OCR CHW scalar parity");
            }
        }
    }

    const float reciprocal = 1.0f / 127.5f;
    baas::normalize_ocr_input(
            src,
            {127.5f, 127.5f, 127.5f},
            {reciprocal, reciprocal, reciprocal},
            normalized
    );
    for (int x = 0; x < 256; ++x) {
        const volatile float scaled = static_cast<float>(x) * reciprocal;
        require_true(
                normalized[static_cast<std::size_t>(x)] == scaled - 1.0f,
                "REC must round before subtracting the bias"
        );
    }

    // Odd and SIMD-boundary widths for both contiguous and non-contiguous ROI steps.
    for (const int width : {1, 3, 7, 15, 16, 17, 31, 32, 33, 640}) {
        const int height = (width == 640) ? 4 : 5;
        cv::Mat full_buf(height + 2, width + 11, CV_8UC3);
        rng.fill(full_buf, cv::RNG::UNIFORM, 0, 256);
        const cv::Mat roi_noncontig = full_buf(cv::Rect(3, 1, width, height));
        const cv::Mat roi_contig = roi_noncontig.clone();

        for (const cv::Mat& candidate : {roi_noncontig, roi_contig}) {
            std::vector<float> out_det;
            baas::normalize_ocr_input(candidate, mean, scale, out_det);
            require_true(out_det.size() == 3 * candidate.total(), "normalize_ocr_input odd-width tensor size");
            for (int y = 0; y < candidate.rows; ++y) {
                for (int x = 0; x < candidate.cols; ++x) {
                    const cv::Vec3b px = candidate.at<cv::Vec3b>(y, x);
                    for (int c = 0; c < 3; ++c) {
                        const std::size_t idx = static_cast<std::size_t>(c) * candidate.total() +
                                                static_cast<std::size_t>(y) * static_cast<std::size_t>(candidate.cols) +
                                                static_cast<std::size_t>(x);
                        const volatile float scaled = static_cast<float>(px[c]) * scale[static_cast<std::size_t>(c)];
                        const float expected = scaled - mean[static_cast<std::size_t>(c)] * scale[static_cast<std::size_t>(c)];
                        require_true(out_det[idx] == expected, "normalize_ocr_input bit-exact odd-width parity");
                    }
                }
            }
        }
    }

    bool rejected_empty = false;
    try {
        baas::normalize_ocr_input(cv::Mat(), mean, scale, normalized);
    } catch (const ValueError&) {
        rejected_empty = true;
    }
    require_true(rejected_empty, "normalize_ocr_input must reject empty Mat");
}

void test_detection_mask_equivalence()
{
    cv::Mat probabilities(3, 256, CV_32F);
    for (int i = 0; i < 256; ++i) {
        const float value = static_cast<float>(i) / 255.0f;
        probabilities.at<float>(0, i) = std::nextafter(value, 0.0f);
        probabilities.at<float>(1, i) = value;
        probabilities.at<float>(2, i) = std::nextafter(value, 1.0f);
    }
    for (int i = 0; i < 256; ++i) {
        const float threshold = static_cast<float>(i) / 255.0f;
        const auto mask = baas::db_probability_mask(probabilities, threshold);
        for (int y = 0; y < probabilities.rows; ++y) {
            for (int x = 0; x < probabilities.cols; ++x) {
                const auto byte = static_cast<unsigned char>(probabilities.at<float>(y, x) * 255.0f);
                const int expected = byte > static_cast<double>(threshold) * 255.0 ? 255 : 0;
                require_true(mask.at<unsigned char>(y, x) == expected, "DbNet byte threshold parity");
            }
        }
    }
}

void test_unclip_oob_and_edge_cases()
{
    // Standard 4-point rectangle expands cleanly.
    const std::vector<cv::Point2f> rect{{10.0f, 10.0f}, {110.0f, 10.0f}, {110.0f, 40.0f}, {10.0f, 40.0f}};
    const cv::RotatedRect expanded = baas::unClip(rect, 1.6f);
    require_true(
            expanded.size.width > 30.0f && expanded.size.height > 30.0f,
            "unClip must expand a valid rectangle"
    );

    // Fewer than 3 vertices must return safe fallback without OOB.
    for (const std::vector<cv::Point2f>& small : {
                 std::vector<cv::Point2f>{},
                 std::vector<cv::Point2f>{{5.0f, 5.0f}},
                 std::vector<cv::Point2f>{{5.0f, 5.0f}, {20.0f, 5.0f}}
         }) {
        const cv::RotatedRect fallback = baas::unClip(small, 1.6f);
        require_true(
                std::isfinite(fallback.size.width) && std::isfinite(fallback.size.height),
                "unClip on <3 points must produce finite fallback"
        );
    }

    // Zero-perimeter degenerate box must not divide by zero or produce NaN.
    const std::vector<cv::Point2f> point_box{{50.0f, 50.0f}, {50.0f, 50.0f}, {50.0f, 50.0f}, {50.0f, 50.0f}};
    const cv::RotatedRect deg = baas::unClip(point_box, 1.6f);
    require_true(
            std::isfinite(deg.size.width) && std::isfinite(deg.size.height),
            "unClip on zero-perimeter box must be finite"
    );

    // Bowtie / pinched hourglass polygon with negative offset splits into multiple Clipper
    // solution paths with different vertex counts (previously triggered heap OOB at OcrUtils.cpp:331).
    const std::vector<cv::Point2f> asymmetric_hourglass{
            {0.0f, 0.0f}, {40.0f, 0.0f}, {40.0f, 20.0f}, {50.0f, 20.0f},
            {50.0f, 0.0f}, {200.0f, 0.0f}, {200.0f, 120.0f}, {50.0f, 120.0f},
            {50.0f, 22.0f}, {40.0f, 22.0f}, {40.0f, 40.0f}, {0.0f, 40.0f}
    };
    const cv::RotatedRect split_res = baas::unClip(asymmetric_hourglass, -0.5f);
    require_true(
            std::isfinite(split_res.size.width) && std::isfinite(split_res.size.height),
            "unClip must safely iterate multi-path Clipper solutions of differing sizes"
    );

    // Self-intersecting 4-point bowtie (can occur from noisy contour approximations).
    const std::vector<cv::Point2f> bowtie{{0.0f, 0.0f}, {100.0f, 50.0f}, {100.0f, 0.0f}, {0.0f, 50.0f}};
    const cv::RotatedRect bowtie_res = baas::unClip(bowtie, 1.6f);
    require_true(
            std::isfinite(bowtie_res.size.width) && std::isfinite(bowtie_res.size.height),
            "unClip on self-intersecting quad must be finite and safe"
    );

    // P1-3 regression: NaN/Inf/extreme coords/huge distances must return empty fast (<50ms) without hang/throw.
    const float qnan = std::numeric_limits<float>::quiet_NaN();
    const float pinf = std::numeric_limits<float>::infinity();
    const float ninf = -std::numeric_limits<float>::infinity();
    const auto make_square = [](float side) {
        return std::vector<cv::Point2f>{
                {0.0f, 0.0f}, {side, 0.0f}, {side, side}, {0.0f, side}
        };
    };
    const std::vector<std::pair<std::vector<cv::Point2f>, float>> adversarial_cases = {
            {{{qnan, 0.0f}, {10.0f, 0.0f}, {10.0f, 10.0f}, {0.0f, 10.0f}}, 1.6f},
            {{{pinf, 0.0f}, {10.0f, 0.0f}, {10.0f, 10.0f}, {0.0f, 10.0f}}, 1.6f},
            {{{ninf, 0.0f}, {10.0f, 0.0f}, {10.0f, 10.0f}, {0.0f, 10.0f}}, 1.6f},
            {rect, qnan},
            {rect, pinf},
            {rect, ninf},
            {make_square(4.0e18f), 1.6f},
            {make_square(-4.0e18f), 1.6f},
            {make_square(5.0e18f), 0.0f},
            {make_square(1.0e11f), 1000.0f},
            {make_square(1.0e5f), 1000.0f}
    };
    const auto start = std::chrono::steady_clock::now();
    for (const auto& [pts, ratio] : adversarial_cases) {
        const cv::RotatedRect res = baas::unClip(pts, ratio);
        require_true(
                std::isfinite(res.center.x) && std::isfinite(res.center.y) &&
                std::isfinite(res.size.width) && std::isfinite(res.size.height) &&
                res.size.width == 0.0f && res.size.height == 0.0f,
                "unClip on adversarial NaN/Inf/extreme inputs must return empty finite RotatedRect"
        );
    }
    const double elapsed_ms = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - start
    ).count();
    require_true(
            elapsed_ms < 50.0,
            "unClip adversarial suite must complete in <50ms, took " + std::to_string(elapsed_ms) + "ms"
    );
}

void test_ort_shutdown_hook_guard_barrier()
{
    // 1. Concurrent teardown barrier: reset() on another thread must wait until active hook finishes.
    {
        auto registry = baas::create_ort_shutdown_registry();
        std::mutex sync_mutex;
        std::condition_variable sync_cv;
        bool hook_entered = false;
        std::atomic<bool> hook_finished{false};
        int owned_state = 42;

        auto guard = baas::register_ort_shutdown_hook(registry, [&]() {
            {
                std::lock_guard<std::mutex> lock(sync_mutex);
                hook_entered = true;
            }
            sync_cv.notify_all();
            std::this_thread::sleep_for(std::chrono::milliseconds(40));
            owned_state = 99;
            hook_finished.store(true, std::memory_order_release);
        });

        std::thread drainer([&]() {
            baas::drain_ort_shutdown_registry(registry);
        });

        {
            std::unique_lock<std::mutex> lock(sync_mutex);
            sync_cv.wait(lock, [&]() { return hook_entered; });
        }

        guard.reset();
        require_true(
                hook_finished.load(std::memory_order_acquire) && owned_state == 99,
                "OrtShutdownHookGuard::reset() must wait for concurrent in-flight hook execution"
        );
        drainer.join();
    }

    // 2. Multi-hook LIFO cancellation: resetting hook 1 while hook 2 is running must not deadlock or run hook 1.
    {
        auto registry = baas::create_ort_shutdown_registry();
        std::mutex sync_mutex;
        std::condition_variable sync_cv;
        bool hook2_entered = false;
        bool release_hook2 = false;
        std::atomic<bool> hook1_ran{false};
        std::atomic<bool> hook2_ran{false};

        auto guard1 = baas::register_ort_shutdown_hook(registry, [&]() {
            hook1_ran.store(true, std::memory_order_release);
        });
        auto guard2 = baas::register_ort_shutdown_hook(registry, [&]() {
            {
                std::lock_guard<std::mutex> lock(sync_mutex);
                hook2_entered = true;
            }
            sync_cv.notify_all();
            std::unique_lock<std::mutex> lock(sync_mutex);
            sync_cv.wait(lock, [&]() { return release_hook2; });
            hook2_ran.store(true, std::memory_order_release);
        });

        std::thread drainer([&]() {
            baas::drain_ort_shutdown_registry(registry);
        });

        {
            std::unique_lock<std::mutex> lock(sync_mutex);
            sync_cv.wait(lock, [&]() { return hook2_entered; });
        }

        // Removing pending hook 1 must complete immediately without waiting for hook 2.
        guard1.reset();
        {
            std::lock_guard<std::mutex> lock(sync_mutex);
            release_hook2 = true;
        }
        sync_cv.notify_all();
        drainer.join();
        guard2.reset();

        require_true(hook2_ran.load(std::memory_order_acquire), "hook 2 must execute");
        require_true(!hook1_ran.load(std::memory_order_acquire), "cancelled hook 1 must not execute");
    }

    // 3. Self-reset inside the hook callback on the same thread must not self-deadlock.
    {
        auto registry = baas::create_ort_shutdown_registry();
        baas::OrtShutdownHookGuard self_guard;
        std::atomic<bool> self_ran{false};
        self_guard = baas::register_ort_shutdown_hook(registry, [&]() {
            self_ran.store(true, std::memory_order_release);
            self_guard.reset();
        });
        baas::drain_ort_shutdown_registry(registry);
        require_true(self_ran.load(std::memory_order_acquire), "self-resetting hook must execute cleanly");
    }
}

void test_shared_model_cache_key_isolation()
{
    const std::filesystem::path det_path = "models/det.onnx";
    const std::filesystem::path rec_path = "models/rec.onnx";
    const std::filesystem::path dict_path = "models/dict.txt";

    const std::string det_base = DbNet::model_cache_key(det_path, -1, 6, true);
    const std::string det_same = DbNet::model_cache_key(det_path, -1, 6, true);
    const std::string det_gpu = DbNet::model_cache_key(det_path, 0, 6, true);
    const std::string det_thr = DbNet::model_cache_key(det_path, -1, 4, true);
    const std::string det_arena = DbNet::model_cache_key(det_path, -1, 6, false);

    require_true(det_base == det_same, "identical DbNet config must produce identical cache key");
    require_true(det_base != det_gpu, "gpu_id must isolate SharedModelCache key");
    require_true(det_base != det_thr, "num_thread must isolate SharedModelCache key");
    require_true(det_base != det_arena, "enable_cpu_memory_arena must isolate SharedModelCache key");

    const std::string rec_base = baas::CrnnNet::model_cache_key(rec_path, dict_path, -1, 6, true);
    const std::string rec_gpu = baas::CrnnNet::model_cache_key(rec_path, dict_path, 1, 6, true);
    const std::string rec_thr = baas::CrnnNet::model_cache_key(rec_path, dict_path, -1, 2, true);
    const std::string rec_arena = baas::CrnnNet::model_cache_key(rec_path, dict_path, -1, 6, false);

    require_true(rec_base != rec_gpu, "CrnnNet gpu_id must isolate cache key");
    require_true(rec_base != rec_thr, "CrnnNet num_thread must isolate cache key");
    require_true(rec_base != rec_arena, "CrnnNet arena setting must isolate cache key");

    SharedModelCache<FakeModel> cache;
    auto [m1, c1] = cache.get_or_create(rec_base, [&]() { return std::make_shared<FakeModel>(rec_base, nullptr); });
    auto [m2, c2] = cache.get_or_create(rec_arena, [&]() { return std::make_shared<FakeModel>(rec_arena, nullptr); });
    auto [m3, c3] = cache.get_or_create(rec_gpu, [&]() { return std::make_shared<FakeModel>(rec_gpu, nullptr); });
    auto [m4, c4] = cache.get_or_create(rec_thr, [&]() { return std::make_shared<FakeModel>(rec_thr, nullptr); });
    require_true(c1 && c2 && c3 && c4, "distinct ORT config keys must create distinct cached entries");
    require_true(m1.get() != m2.get() && m1.get() != m3.get() && m1.get() != m4.get(),
                 "distinct ORT config keys must not alias instances");
    m1.reset();
    m2.reset();
    m3.reset();
    m4.reset();
    require_true(cache.try_release_all() == 0, "all isolated cache entries must release cleanly");
}

void test_ort_and_yolo_safety()
{
    // Verify shared_ort_env() is a stable process-wide singleton across threads.
    const Ort::Env* env_main = &baas::shared_ort_env();
    const Ort::Env* env_worker = nullptr;
    std::thread worker([&]() {
        env_worker = &baas::shared_ort_env();
    });
    worker.join();
    require_true(env_main == env_worker, "shared_ort_env() must return identical singleton across threads");

    // OrtSessionRunner on missing path must throw PathError cleanly.
    {
        OrtSessionRunner runner;
        require_true(!runner.is_loaded(), "fresh OrtSessionRunner must not be loaded");
        bool threw_path = false;
        try {
            OrtRunConfig cfg;
            runner.load_session("nonexistent_model_file.onnx", cfg);
        } catch (const PathError&) {
            threw_path = true;
        }
        require_true(threw_path, "OrtSessionRunner::load_session on missing file must throw PathError");
    }

    // Uninitialized BAAS_Yolo_v8 stack + heap construction/destruction must never crash (was delete[] void* UB!).
    for (int i = 0; i < 8; ++i) {
        BAAS_Yolo_v8 stack_yolo;
        auto heap_yolo = std::make_unique<BAAS_Yolo_v8>();
        cv::Mat bgr(720, 1280, CV_8UC3, cv::Scalar(10, 20, 30));
        cv::Mat letterboxed;
        heap_yolo->preprocess_input_image(bgr, letterboxed);
        require_true(
                letterboxed.rows == 640 && letterboxed.cols == 640 && letterboxed.type() == CV_8UC3,
                "YOLO preprocess_input_image must produce 640x640 RGB canvas"
        );
    }

    // Calling run_session / warm_up before init_model must throw RuntimeError deterministically.
    {
        BAAS_Yolo_v8 uninited;
        bool threw_run = false;
        try {
            cv::Mat dummy(640, 640, CV_8UC3, cv::Scalar::all(0));
            yolo_res out;
            uninited.run_session(dummy, out);
        } catch (const RuntimeError&) {
            threw_run = true;
        }
        require_true(threw_run, "run_session before init_model must throw RuntimeError");
    }

    // FP16 model with gpu_id < 0 (or non-CUDA build) must throw RuntimeError cleanly and destroy safely.
    {
        BAAS_Yolo_v8 half_yolo;
        yolo_d cfg;
        cfg.modelType = yolo_model_type::YOLO_DETECT_V8_HALF;
        cfg.gpu_id = -1;
        const std::vector<std::string> classes = {"aru", "shiroko"};
        bool threw_half = false;
        try {
            half_yolo.init_model(cfg, classes);
        } catch (const RuntimeError&) {
            threw_half = true;
        }
        require_true(threw_half, "YOLO_DETECT_V8_HALF with gpu_id=-1 must throw RuntimeError");
    }

    // Missing ONNX file with explicit classes reference must throw RuntimeError and keep state atomic.
    {
        BAAS_Yolo_v8 missing_yolo;
        yolo_d cfg;
        cfg.modelType = yolo_model_type::YOLO_DETECT_V8;
        cfg.model_path = "definitely_missing_yolo_model.onnx";
        const std::vector<std::string> classes = {"hoshino", "wakamo"};
        bool threw_missing = false;
        try {
            missing_yolo.init_model(cfg, classes);
        } catch (const RuntimeError&) {
            threw_missing = true;
        }
        require_true(threw_missing, "missing YOLO ONNX path must throw RuntimeError");
        require_true(missing_yolo.get_classes().empty(), "failed init_model must not partially mutate classes");
    }
}

void test_rotate_crop_huge_box_edge_cap()
{
    // Huge or int-overflowing box edges must be capped (32768 px) instead of allocating GBs or casting UB.
    const cv::Mat src(720, 1280, CV_8UC3, cv::Scalar(1, 2, 3));
    const cv::Mat wide = baas::getRotateCropImage(src, {{0, 0}, {500000000, 0}, {500000000, 10}, {0, 10}});
    require_true(wide.cols == 32768 && wide.rows == 10, "getRotateCropImage must cap a 5e8 px edge at 32768");
    const cv::Mat overflow = baas::getRotateCropImage(
            src, {{-2000000000, 0}, {2000000000, 0}, {2000000000, 10}, {-2000000000, 10}}
    );
    require_true(overflow.cols == 32768 && overflow.rows == 10,
                 "getRotateCropImage must cap a 4e9 px edge at 32768 without int overflow");
}

void test_yolo_letterbox_external_buffer_and_fused_blob_parity()
{
    BAAS_Yolo_v8 yolo;

    // An external-memory Out (u == nullptr) overlapping In must never be reused as the canvas.
    {
        std::vector<unsigned char> raw(static_cast<std::size_t>(640) * 640 * 3, 0);
        cv::Mat ext_out(640, 640, CV_8UC3, raw.data());
        cv::Mat ext_in(320, 640, CV_8UC3, raw.data() + static_cast<std::size_t>(320) * 640 * 3);
        cv::randu(ext_in, cv::Scalar::all(1), cv::Scalar::all(256));
        const cv::Mat in_before = ext_in.clone();
        (void)yolo.preprocess_input_image_with_scale(ext_in, ext_out);
        require_true(cv::norm(ext_in, in_before, cv::NORM_INF) == 0.0,
                     "letterbox must not write through an external Out buffer that overlaps In");
        require_true(ext_out.data != raw.data() && ext_out.rows == 640 && ext_out.cols == 640,
                     "letterbox must allocate its own canvas for external-memory Out");
    }

    // Fused run_session packing must equal preprocess_input_image_with_scale + fill_yolo_blob, bit for bit.
    cv::RNG rng(20261231);
    cv::Mat storage(402, 650, CV_8UC3);
    rng.fill(storage, cv::RNG::UNIFORM, 0, 256);
    std::vector<cv::Mat> inputs = {storage(cv::Rect(3, 1, 640, 400))};
    for (const cv::Size sz : {cv::Size(1280, 720), cv::Size(720, 1280), cv::Size(7, 3), cv::Size(1, 1), cv::Size(641, 2)}) {
        for (const int type : {CV_8UC3, CV_8UC1}) {
            cv::Mat img(sz, type);
            rng.fill(img, cv::RNG::UNIFORM, 0, 256);
            inputs.push_back(img);
        }
    }
    for (const cv::Mat& input : inputs) {
        cv::Mat canvas;
        (void)yolo.preprocess_input_image_with_scale(input, canvas);
        const float x_scale = static_cast<float>(input.cols) / 640.0f;
        const float y_scale = static_cast<float>(input.rows) / 640.0f;
        const float scale = (std::max)(x_scale, y_scale);
        const int cols = x_scale >= y_scale
                ? 640
                : std::clamp(static_cast<int>(static_cast<float>(input.cols) / scale), 1, 640);
        const int rows = y_scale >= x_scale
                ? 640
                : std::clamp(static_cast<int>(static_cast<float>(input.rows) / scale), 1, 640);
        cv::Mat resized;
        if (input.cols != cols || input.rows != rows) {
            cv::resize(input, resized, cv::Size(cols, rows));
        } else {
            resized = input;
        }

        std::vector<float> ref32;
        std::vector<float> got32;
        std::vector<Ort::Float16_t> ref16;
        std::vector<Ort::Float16_t> got16;
        baas::fill_yolo_blob(canvas, ref32);
        baas::fill_yolo_blob(canvas, ref16);
        baas::fill_yolo_letterbox_blob(resized, 640, 640, got32);
        baas::fill_yolo_letterbox_blob(resized, 640, 640, got16);
        require_true(ref32.size() == got32.size() &&
                     std::memcmp(ref32.data(), got32.data(), ref32.size() * sizeof(float)) == 0,
                     "fused FP32 letterbox blob must be bit-exact vs preprocess + fill_yolo_blob");
        require_true(ref16.size() == got16.size() &&
                     std::memcmp(ref16.data(), got16.data(), ref16.size() * sizeof(Ort::Float16_t)) == 0,
                     "fused FP16 letterbox blob must be bit-exact vs preprocess + fill_yolo_blob");
    }

    bool rejected_oversized = false;
    try {
        std::vector<float> blob;
        baas::fill_yolo_letterbox_blob(cv::Mat(700, 10, CV_8UC3, cv::Scalar::all(0)), 640, 640, blob);
    } catch (const ValueError&) {
        rejected_oversized = true;
    }
    require_true(rejected_oversized, "fill_yolo_letterbox_blob must reject images larger than the target");
}

class ScopedTempDir {
public:
    ScopedTempDir()
    {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        root_ = std::filesystem::temp_directory_path() / ("baas_ocr_yolo_test_" + std::to_string(stamp));
        std::filesystem::create_directories(root_);
    }

    ~ScopedTempDir()
    {
        std::error_code ec;
        std::filesystem::remove_all(root_, ec);
    }

    ScopedTempDir(const ScopedTempDir&) = delete;
    ScopedTempDir& operator=(const ScopedTempDir&) = delete;

    [[nodiscard]] const std::filesystem::path& path() const noexcept
    {
        return root_;
    }

private:
    std::filesystem::path root_;
};

std::filesystem::path find_ocr_models_dir(const char* argv0)
{
    std::vector<std::filesystem::path> roots;
    roots.push_back(std::filesystem::current_path());
    if (argv0 != nullptr && *argv0 != '\0') {
        std::error_code ec;
        const auto exe_path = std::filesystem::weakly_canonical(std::filesystem::path(argv0), ec);
        if (!ec && exe_path.has_parent_path()) {
            roots.push_back(exe_path.parent_path());
        }
    }

    const std::vector<std::filesystem::path> rel_candidates = {
            std::filesystem::path("bin") / "resource" / "ocr_models",
            std::filesystem::path("baas-resources") / "resource" / "ocr_models",
            std::filesystem::path("resource") / "ocr_models"
    };

    for (const auto& start : roots) {
        std::filesystem::path cur = start;
        for (int depth = 0; depth < 6; ++depth) {
            for (const auto& rel : rel_candidates) {
                const auto candidate = cur / rel;
                if (std::filesystem::exists(candidate / "PP-OCRv6_tiny_det_infer.onnx") &&
                    std::filesystem::exists(candidate / "PP-OCRv6_small_rec_infer.onnx") &&
                    std::filesystem::exists(candidate / "dict_ppocr_v6_small.txt") &&
                    std::filesystem::exists(candidate / "PP-OCRv6_small_rec_digits_infer.onnx") &&
                    std::filesystem::exists(candidate / "dict_auto_fight_digits.txt")) {
                    return candidate;
                }
            }
            if (!cur.has_parent_path() || cur.parent_path() == cur) {
                break;
            }
            cur = cur.parent_path();
        }
    }
    return {};
}

cv::Mat make_single_line_image()
{
    cv::Mat img(48, 220, CV_8UC3, cv::Scalar(255, 255, 255));
    cv::putText(
            img,
            "BAAS 2026",
            cv::Point(12, 34),
            cv::FONT_HERSHEY_SIMPLEX,
            1.0,
            cv::Scalar(0, 0, 0),
            2,
            cv::LINE_AA
    );
    return img;
}

cv::Mat make_document_image()
{
    cv::Mat img(160, 440, CV_8UC3, cv::Scalar(255, 255, 255));
    cv::putText(
            img,
            "BLUE ARCHIVE 12345",
            cv::Point(28, 96),
            cv::FONT_HERSHEY_SIMPLEX,
            1.0,
            cv::Scalar(0, 0, 0),
            2,
            cv::LINE_AA
    );
    return img;
}

void configure_ocr_test_environment(
        const std::filesystem::path& temp_root,
        const std::filesystem::path& ocr_models_dir
)
{
    const auto res_dir = temp_root / "resource";
    std::filesystem::create_directories(res_dir);

    const nlohmann::json test_static = {
            {"ocr_model_name", {
                    {"en-us", {
                            {"det", "PP-OCRv6_tiny_det_infer.onnx"},
                            {"rec", "PP-OCRv6_small_rec_infer.onnx"},
                            {"dict", "dict_ppocr_v6_small.txt"}
                    }},
                    {"en-us-only-rec", {
                            {"rec", "PP-OCRv6_small_rec_infer.onnx"},
                            {"dict", "dict_ppocr_v6_small.txt"}
                    }},
                    {"en-us-empty-det", {
                            {"det", ""},
                            {"rec", "PP-OCRv6_small_rec_infer.onnx"},
                            {"dict", "dict_ppocr_v6_small.txt"}
                    }},
                    {"auto_fight_digits", {
                            {"rec", "PP-OCRv6_small_rec_digits_infer.onnx"},
                            {"dict", "dict_auto_fight_digits.txt"}
                    }}
            }}
    };

    std::ofstream ofs(res_dir / "static.json", std::ios::binary);
    require_true(ofs.is_open(), "failed to write temporary static.json for OCR tests");
    ofs << test_static.dump(2);
    ofs.close();

    baas::init_path(temp_root);
    baas::static_config = BAASStaticConfig::getStaticConfig();
    baas::BAAS_OCR_MODEL_DIR = ocr_models_dir;
}

void test_ort_runner_reset_and_cuda_fallback(const std::filesystem::path& models)
{
    const auto digits_model = models / "PP-OCRv6_small_rec_digits_infer.onnx";

    OrtSessionRunner runner;
    OrtRunConfig gpu_cfg;
    gpu_cfg.gpu_id = 0;
    gpu_cfg.num_thread = 6;
    gpu_cfg.enable_cpu_memory_arena = true;
    gpu_cfg.component_tag = "FallbackTest";

    // Requesting CUDA on a CPU-only build (or invalid GPU) must gracefully fall back to CPU.
    runner.load_session(digits_model, gpu_cfg);
    require_true(runner.is_loaded(), "runner must be loaded after CUDA->CPU fallback");
    require_true(runner.model_path() == digits_model, "model_path must match loaded model");
#ifndef __CUDA__
    require_true(!runner.using_cuda(), "CPU build must not report using_cuda=true");
    require_true(runner.degraded_to_cpu(), "CPU build with gpu_id>=0 must report degraded_to_cpu=true");
    require_true(!runner.degraded_reason().empty(), "degraded_reason must explain fallback");
#else
    require_true(runner.using_cuda() || runner.degraded_to_cpu(), "CUDA build must use CUDA or record fallback");
#endif

    // reset() must clear model_path_ and degradation metadata cleanly.
    runner.reset();
    require_true(!runner.is_loaded(), "reset() must unload session");
    require_true(runner.model_path().empty(), "reset() must clear model_path_");
    require_true(!runner.using_cuda(), "reset() must clear using_cuda_");
    require_true(!runner.degraded_to_cpu(), "reset() must clear degraded_to_cpu_");
    require_true(runner.degraded_reason().empty(), "reset() must clear degraded_reason_");

    // Normal CPU load must not report degradation and must report FP32 input tensor dtype.
    bool threw_unloaded_dtype = false;
    try {
        (void)runner.input_element_type(0);
    } catch (const RuntimeError&) {
        threw_unloaded_dtype = true;
    }
    require_true(threw_unloaded_dtype, "input_element_type before load_session must throw RuntimeError");

    OrtRunConfig cpu_cfg;
    cpu_cfg.gpu_id = -1;
    cpu_cfg.num_thread = 6;
    cpu_cfg.enable_cpu_memory_arena = true;
    runner.load_session(digits_model, cpu_cfg);
    require_true(runner.is_loaded() && !runner.degraded_to_cpu() && runner.degraded_reason().empty(),
                 "normal CPU load must not be marked degraded");
    require_true(
            runner.input_element_type(0) == ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT,
            "digits ONNX model input 0 must report ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT"
    );
    bool threw_oob_dtype = false;
    try {
        (void)runner.input_element_type(runner.input_count());
    } catch (const RuntimeError&) {
        threw_oob_dtype = true;
    }
    require_true(threw_oob_dtype, "input_element_type with out-of-range index must throw RuntimeError");
    runner.reset();
    require_true(runner.model_path().empty(), "second reset() must clear model_path_");
}

void test_baasocr_g2_defaults_and_uninitialized_rejection()
{
    BAASOCR engine;
    engine.update_valid_languages();

    // Temp test dir has no global_setting.json: g2 defaults (gpu_id=-1, num_thread=6, arena=true) must apply.
    const baas::BAASOcrInitDefaults fresh_defaults = engine.resolved_init_defaults();
    require_true(
            fresh_defaults.gpu_id == -1 &&
            fresh_defaults.num_thread == 6 &&
            fresh_defaults.enable_cpu_memory_arena,
            "BAASOCR must default to g2 (gpu_id=-1, num_thread=6, enable_cpu_memory_arena=true)"
    );

    // Passing default BAASOcrRuntimeSettings with loaded_from_file=false must NOT override g2 defaults.
    baas::BAASOcrRuntimeSettings unloaded_settings;
    require_true(
            !unloaded_settings.loaded_from_file &&
            unloaded_settings.num_thread == 4 &&
            !unloaded_settings.enable_cpu_memory_arena,
            "sanity check default BAASOcrRuntimeSettings struct fields"
    );
    engine.set_runtime_settings(unloaded_settings);
    const baas::BAASOcrInitDefaults preserved_defaults = engine.resolved_init_defaults();
    require_true(
            preserved_defaults.gpu_id == -1 &&
            preserved_defaults.num_thread == 6 &&
            preserved_defaults.enable_cpu_memory_arena,
            "set_runtime_settings with loaded_from_file=false must preserve g2 (6, true) defaults"
    );

    // Passing settings loaded from a real file must override g2 defaults.
    baas::BAASOcrRuntimeSettings file_settings;
    file_settings.gpu_id = -1;
    file_settings.num_thread = 3;
    file_settings.enable_cpu_memory_arena = false;
    file_settings.loaded_from_file = true;
    engine.set_runtime_settings(file_settings);
    const baas::BAASOcrInitDefaults loaded_defaults = engine.resolved_init_defaults();
    require_true(
            loaded_defaults.gpu_id == -1 &&
            loaded_defaults.num_thread == 3 &&
            !loaded_defaults.enable_cpu_memory_arena,
            "loaded settings file must override g2 defaults"
    );

    // P1-2 defense-in-depth: calling OCR methods on an uninitialized language must throw RuntimeError.
    const cv::Mat line_img = make_single_line_image();
    bool threw_line = false;
    try {
        TextLine out;
        engine.ocr_for_single_line("en-us", line_img, out);
    } catch (const RuntimeError&) {
        threw_line = true;
    }
    require_true(threw_line, "ocr_for_single_line on uninitialized language must throw RuntimeError");

    bool threw_ocr = false;
    try {
        OcrResult out;
        engine.ocr("en-us", line_img, out);
    } catch (const RuntimeError&) {
        threw_ocr = true;
    }
    require_true(threw_ocr, "ocr on uninitialized language must throw RuntimeError");

    bool threw_boxes = false;
    try {
        std::vector<TextBox> out;
        engine.get_text_boxes("en-us", line_img, out);
    } catch (const RuntimeError&) {
        threw_boxes = true;
    }
    require_true(threw_boxes, "get_text_boxes on uninitialized language must throw RuntimeError");

    engine.shutdown();
}

void test_shared_pool_concurrent_inference(const std::filesystem::path& models)
{
    baas::CrnnNet recognizer;
    recognizer.configure(models / "PP-OCRv6_small_rec_infer.onnx", models / "dict_ppocr_v6_small.txt");
    recognizer.initModel();
    DbNet detector;
    detector.configure(models / "PP-OCRv6_tiny_det_infer.onnx");
    const auto line = make_single_line_image();
    const auto original = line.clone();
    const auto reference = recognizer.getTextLine(line);
    const auto document = make_document_image();
    const auto scale = baas::getScaleParam(document, 320);
    const auto boxes = detector.getTextBoxes(document, scale, 0.5f, 0.3f, 1.6f);
    require_true(!reference.text.empty() && !boxes.empty(), "real REC and DET reference outputs");
    std::vector<std::future<void>> workers;
    for (int worker = 0; worker < 4; ++worker) {
        workers.push_back(std::async(std::launch::async, [&, worker]() {
            for (int round = 0; round < 3; ++round) {
                if (worker == 0) {
                    const auto actual = detector.getTextBoxes(document, scale, 0.5f, 0.3f, 1.6f);
                    require_true(
                            actual.size() == boxes.size() && actual.front().boxPoint == boxes.front().boxPoint,
                            "shared ORT pool changed detection"
                    );
                } else {
                    const auto actual = recognizer.getTextLines({line});
                    require_true(
                            actual.size() == 1 && actual[0].text == reference.text &&
                            actual[0].charScores == reference.charScores,
                            "shared REC output changed"
                    );
                }
            }
        }));
    }
    for (auto& worker : workers) {
        worker.get();
    }
    require_true(cv::norm(line, original, cv::NORM_INF) == 0, "recognition must not alter borrowed pixels");
}

void test_lazy_dbnet_not_loaded_on_init_or_single_line()
{
    BAASOCR engine;
    engine.update_valid_languages();
    require_true(engine.is_valid_language("en-us"), "en-us must be a valid OCR language");

    const std::vector<int> ret = engine.init({"en-us"}, -1, 2, false);
    require_true(ret.size() == 1 && ret[0] == 1, "BAASOCR::init({en-us}) must return [1]");
    require_true(engine.language_inited("en-us"), "en-us must be marked initialized");
    require_true(
            !engine.det_model_loaded("en-us"),
            "DbNet must remain unloaded immediately after BAASOCR::init"
    );

    const cv::Mat line_img = make_single_line_image();
    TextLine line_res;
    engine.ocr_for_single_line("en-us", line_img, line_res);
    require_true(!line_res.text.empty(), "ocr_for_single_line must recognize synthetic English text");
    require_true(
            !engine.det_model_loaded("en-us"),
            "DbNet must remain unloaded after ocr_for_single_line"
    );

    engine.shutdown();
}

void test_lazy_dbnet_first_detection_and_concurrent_load(const std::filesystem::path& ocr_models_dir)
{
    // Verify DbNet configure() reset and exception-safe retry before concurrent BAASOCR check.
    {
        DbNet direct_db;
        direct_db.configure(ocr_models_dir / "missing_det_model.onnx", -1, 2, false);
        require_true(!direct_db.is_initialized(), "fresh configured DbNet must not be initialized");

        bool threw_missing = false;
        try {
            direct_db.ensure_initialized();
        } catch (const PathError&) {
            threw_missing = true;
        }
        require_true(threw_missing, "ensure_initialized on missing DbNet path must throw PathError");
        require_true(
                !direct_db.is_initialized(),
                "failed DbNet load must leave initialized flag false for retry"
        );

        direct_db.configure(ocr_models_dir / "PP-OCRv6_tiny_det_infer.onnx", -1, 2, false);
        direct_db.ensure_initialized();
        require_true(direct_db.is_initialized(), "DbNet retry with valid model path must succeed");

        direct_db.configure(ocr_models_dir / "PP-OCRv6_tiny_det_infer.onnx", -1, 2, false);
        require_true(!direct_db.is_initialized(), "DbNet::configure must reset initialized state");
    }

    BAASOCR engine;
    engine.update_valid_languages();
    const std::vector<int> ret = engine.init({"en-us"}, -1, 2, false);
    require_true(ret.size() == 1 && ret[0] == 1, "BAASOCR::init({en-us}) must succeed");
    require_true(!engine.det_model_loaded("en-us"), "DbNet must start unloaded before detection");

    const cv::Mat doc_img = make_document_image();
    constexpr int kWorkerCount = 6;
    std::atomic<int> ready_count{0};
    std::atomic<bool> start_flag{false};
    std::mutex error_mutex;
    std::exception_ptr first_error;
    std::vector<std::thread> workers;
    workers.reserve(kWorkerCount);

    for (int i = 0; i < kWorkerCount; ++i) {
        workers.emplace_back([&, i]() {
            ready_count.fetch_add(1, std::memory_order_release);
            while (!start_flag.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            try {
                if (i % 2 == 0) {
                    std::vector<TextBox> boxes;
                    engine.get_text_boxes("en-us", doc_img, boxes);
                    require_true(!boxes.empty(), "concurrent get_text_boxes must detect text boxes");
                } else {
                    OcrResult ocr_res;
                    engine.ocr("en-us", doc_img, ocr_res);
                    require_true(!ocr_res.textBlocks.empty(), "concurrent ocr must return text blocks");
                }
            } catch (...) {
                std::lock_guard<std::mutex> lock(error_mutex);
                if (!first_error) {
                    first_error = std::current_exception();
                }
            }
        });
    }

    while (ready_count.load(std::memory_order_acquire) < kWorkerCount) {
        std::this_thread::yield();
    }
    start_flag.store(true, std::memory_order_release);

    for (auto& w : workers) {
        w.join();
    }
    if (first_error) {
        std::rethrow_exception(first_error);
    }

    require_true(
            engine.det_model_loaded("en-us"),
            "DbNet must report loaded after first concurrent get_text_boxes/ocr calls"
    );
    require_true(engine.release("en-us"), "releasing en-us must return true");
    require_true(!engine.det_model_loaded("en-us"), "released language must report det_model_loaded=false");
    engine.shutdown();
}

void test_only_rec_profile_and_runtime_guards()
{
    BAASOCR engine;
    engine.update_valid_languages();

    const std::vector<std::string> profiles = {"en-us-only-rec", "en-us-empty-det", "auto_fight_digits"};
    const std::vector<int> ret = engine.init(profiles, -1, 2, false);
    require_true(
            ret.size() == 3 && ret[0] == 1 && ret[1] == 1 && ret[2] == 1,
            "only_rec profiles must initialize cleanly"
    );

    const cv::Mat line_img = make_single_line_image();
    cv::Mat digits_img(48, 160, CV_8UC3, cv::Scalar(255, 255, 255));
    cv::putText(
            digits_img,
            "12345",
            cv::Point(16, 36),
            cv::FONT_HERSHEY_SIMPLEX,
            1.1,
            cv::Scalar(0, 0, 0),
            2,
            cv::LINE_AA
    );
    const cv::Mat doc_img = make_document_image();

    for (const auto& lang : profiles) {
        require_true(engine.language_inited(lang), lang + " must be initialized");
        require_true(!engine.det_model_loaded(lang), lang + " must never load DbNet");

        TextLine line_res;
        const bool is_digits = (lang == "auto_fight_digits");
        engine.ocr_for_single_line(
                lang,
                is_digits ? digits_img : line_img,
                line_res,
                "",
                is_digits ? "0123456789" : ""
        );
        if (is_digits) {
            require_true(
                    line_res.text == "12345",
                    "auto_fight_digits must accurately recognize synthetic digits, got: " + line_res.text
            );
        } else {
            require_true(!line_res.text.empty(), lang + " ocr_for_single_line must recognize text");
        }
        require_true(!engine.det_model_loaded(lang), lang + " det_model_loaded must stay false");

        bool threw_ocr = false;
        try {
            OcrResult ocr_res;
            engine.ocr(lang, doc_img, ocr_res);
        } catch (const RuntimeError&) {
            threw_ocr = true;
        }
        require_true(threw_ocr, lang + " ocr() must throw RuntimeError in only_rec mode");

        bool threw_boxes = false;
        try {
            std::vector<TextBox> boxes;
            engine.get_text_boxes(lang, doc_img, boxes);
        } catch (const RuntimeError&) {
            threw_boxes = true;
        }
        require_true(threw_boxes, lang + " get_text_boxes() must throw RuntimeError in only_rec mode");
    }

    engine.shutdown();
}

void test_real_ocr_json_angle_net_compatibility()
{
    BAASOCR engine;
    engine.update_valid_languages();
    const std::vector<int> ret = engine.init({"en-us"}, -1, 2, false);
    require_true(ret.size() == 1 && ret[0] == 1, "en-us init must succeed");

    const cv::Mat doc_img = make_document_image();
    OcrResult res;
    engine.ocr("en-us", doc_img, res);
    require_true(engine.det_model_loaded("en-us"), "DbNet must be loaded after real ocr()");
    require_true(!res.textBlocks.empty(), "real ocr() must produce at least one TextBlock");

    for (const auto& blk : res.textBlocks) {
        require_true(blk.angleIndex == 0, "default upright angleIndex must be 0");
        require_true(blk.angleScore == 1.0f, "default upright angleScore must be 1.0f");
        require_true(blk.angleTime == 0.0, "default upright angleTime must be 0.0");
    }

    nlohmann::json j_out;
    BAASOCR::ocrResult2json(res, j_out, 0b111);
    require_true(
            j_out.contains("text_list") && j_out["text_list"].is_array() && !j_out["text_list"].empty(),
            "ocrResult2json(0b111) must contain non-empty text_list"
    );
    for (const auto& item : j_out["text_list"]) {
        require_true(item.contains("angle_net"), "text_list entry must include angle_net when bit 0b001 is set");
        require_true(item["angle_net"]["index"].get<int>() == 0, "angle_net.index must be 0");
        require_true(item["angle_net"]["score"].get<double>() == 1.0, "angle_net.score must be 1.0");
        require_true(item["angle_net"]["time"].get<double>() == 0.0, "angle_net.time must be 0");
        require_true(item.contains("char_scores"), "text_list entry must include char_scores");
        require_true(item.contains("position"), "text_list entry must include position");
    }

    engine.shutdown();
}

} // namespace

int main(int argc, char** argv)
{
    test_shared_model_cache_dedup_and_concurrency();
    test_thread_pool_and_shared_model_cache_release();
    test_utf8_unique_characters();
    test_ocr_instance_thread_safety_and_json();
    test_ctc_boundaries();
    test_rotate_crop_image_equivalence_and_edge_cases();
    test_image_tensor_equivalence();
    test_detection_mask_equivalence();
    test_unclip_oob_and_edge_cases();
    test_ort_shutdown_hook_guard_barrier();
    test_shared_model_cache_key_isolation();
    test_ort_and_yolo_safety();
    test_rotate_crop_huge_box_edge_cap();
    test_yolo_letterbox_external_buffer_and_fused_blob_parity();

    const std::filesystem::path ocr_models_dir = find_ocr_models_dir(argc > 0 ? argv[0] : nullptr);
    require_true(!ocr_models_dir.empty(), "failed to locate resource/ocr_models for lazy DbNet tests");

    ScopedTempDir temp_dir;
    configure_ocr_test_environment(temp_dir.path(), ocr_models_dir);

    test_ort_runner_reset_and_cuda_fallback(ocr_models_dir);
    test_baasocr_g2_defaults_and_uninitialized_rejection();
    test_shared_pool_concurrent_inference(ocr_models_dir);
    test_lazy_dbnet_not_loaded_on_init_or_single_line();
    test_lazy_dbnet_first_detection_and_concurrent_load(ocr_models_dir);
    test_only_rec_profile_and_runtime_guards();
    test_real_ocr_json_angle_net_compatibility();

    std::cout << "OcrYoloTest PASSED all checks." << std::endl;
    return 0;
}
