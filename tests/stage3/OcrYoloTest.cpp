#include "inference/OrtSessionRunner.h"
#include "ocr/BAASOCR.h"
#include "ocr/SharedModelCache.h"
#include "yolo/BAAS_yolo.h"

#if defined(BAAS_CPP_BAAS_H_) || defined(BAAS_BAAS_H_)
#error "Inference/OCR/YOLO headers must never transitively include BAAS.h!"
#endif

#include <atomic>
#include <chrono>
#include <exception>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "BAASExceptions.h"
#include "BAASGlobals.h"
#include "BAASLogger.h"
#include "ThreadPool.h"
#include "config/BAASStaticConfig.h"

using baas::BAAS_Yolo_v8;
using baas::BAASOCR;
using baas::BAASLogger;
using baas::BAASStaticConfig;
using baas::DbNet;
using baas::LoggerMode;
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
    require_true(!engine.is_thread_pool_enabled(), "thread pool must default to disabled");
    engine.enable_thread_pool(2);
    require_true(engine.is_thread_pool_enabled(), "enable_thread_pool must activate pool");
    engine.enable_thread_pool(3);
    require_true(engine.is_thread_pool_enabled(), "re-enabling thread pool must replace cleanly");
    engine.disable_thread_pool();
    require_true(!engine.is_thread_pool_enabled(), "disable_thread_pool must stop pool");

    require_true(!engine.language_inited("zh-cn"), "uninitialized language must return false");
    require_true(!engine.release("zh-cn"), "releasing uninitialized language must return false");

    // Concurrent readers & thread-pool toggles on BAASOCR must be race-free.
    std::vector<std::thread> threads;
    for (int i = 0; i < 6; ++i) {
        threads.emplace_back([&, i]() {
            for (int k = 0; k < 30; ++k) {
                if (i == 0 && k % 10 == 0) {
                    engine.enable_thread_pool(2);
                } else if (i == 1 && k % 10 == 5) {
                    engine.disable_thread_pool();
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

    // Missing ONNX file with explicit classes reference must throw RuntimeError and preserve classes safely.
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
        require_true(missing_yolo.get_classes() == classes, "classes passed by const reference must be stored");
    }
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
                nullptr,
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
    BAASLogger::set_global_mode(LoggerMode::NULL_SINK);
    baas::BAASGlobalLogger = baas::GlobalLogger::getGlobalLogger();

    test_shared_model_cache_dedup_and_concurrency();
    test_thread_pool_and_shared_model_cache_release();
    test_utf8_unique_characters();
    test_ocr_instance_thread_safety_and_json();
    test_ort_and_yolo_safety();

    const std::filesystem::path ocr_models_dir = find_ocr_models_dir(argc > 0 ? argv[0] : nullptr);
    require_true(!ocr_models_dir.empty(), "failed to locate resource/ocr_models for lazy DbNet tests");

    ScopedTempDir temp_dir;
    configure_ocr_test_environment(temp_dir.path(), ocr_models_dir);

    test_lazy_dbnet_not_loaded_on_init_or_single_line();
    test_lazy_dbnet_first_detection_and_concurrent_load(ocr_models_dir);
    test_only_rec_profile_and_runtime_guards();
    test_real_ocr_json_angle_net_compatibility();

    std::cout << "OcrYoloTest PASSED all checks." << std::endl;
    return 0;
}
