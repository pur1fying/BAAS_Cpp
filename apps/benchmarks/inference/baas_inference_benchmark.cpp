#include <algorithm>
#include <array>
#include <cstddef>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

#include <benchmark/benchmark.h>
#include <opencv2/core/ocl.hpp>
#include <opencv2/imgproc.hpp>

#include "ThreadPool.h"
#include "log/BAASLogSystem.h"
#include "ocr/CrnnNet.h"
#include "ocr/DbNet.h"
#include "ocr/OcrUtils.h"
#include "utils/BAASImageUtil.h"
#include "yolo/BAAS_yolo.h"

namespace {

// Cycle over more than 128 MiB of actual pixels per source, excluding row padding.
class ImageRing {
public:
    explicit ImageRing(const cv::Mat& sample, int padding = 0)
    {
        const std::size_t sample_bytes = sample.total() * sample.elemSize();
        const std::size_t count = static_cast<std::size_t>((128ULL << 20) / sample_bytes + 1ULL);
        cv::Mat slab(static_cast<int>(count) * sample.rows, sample.cols + padding, sample.type());
        frames_.reserve(count);
        for (std::size_t i = 0; i < count; ++i) {
            const cv::Rect roi(0, static_cast<int>(i) * sample.rows, sample.cols, sample.rows);
            frames_.push_back(slab(roi));
            sample.copyTo(frames_.back());
        }
    }

    const cv::Mat& next(bool cold)
    {
        if (cold) {
            cursor_ = (cursor_ + 1) % frames_.size();
        }
        return frames_[cold ? cursor_ : 0];
    }

private:
    std::vector<cv::Mat> frames_;
    std::size_t cursor_ = 0;
};

template <typename Work>
void measure(const std::string& name, Work work)
{
    for (const bool cold : {false, true}) {
        const std::string label = name + (cold ? "/Cold" : "/Hot");
        benchmark::RegisterBenchmark(label.c_str(), [work, cold](benchmark::State& state) {
            for (auto _ : state) {
                auto result = work(cold);
                benchmark::DoNotOptimize(result);
                benchmark::ClobberMemory();
            }
        })->UseRealTime()->Unit(benchmark::kMillisecond);
    }
}

void run(const std::filesystem::path& resources)
{
    const auto ocr = resources / "ocr_models";
    const auto models = resources / "yolo_models";
    baas::CrnnNet rec;
    rec.configure(ocr / "PP-OCRv6_small_rec_infer.onnx", ocr / "dict_ppocr_v6_small.txt");
    rec.initModel();
    baas::CrnnNet digits;
    digits.configure(ocr / "PP-OCRv6_small_rec_digits_infer.onnx", ocr / "dict_auto_fight_digits.txt");
    digits.initModel();
    baas::DbNet det;
    det.configure(ocr / "PP-OCRv6_tiny_det_infer.onnx");
    baas::BAAS_Yolo_v8 yolo;
    baas::yolo_d options;
    options.model_path = models / "best.onnx";
    options.yaml_path = models / "data.yaml";
    yolo.init_model(options);
    yolo.warm_up();

    cv::Mat text = baas::read_bgr_image(ocr / "test_images" / "en-us.png");
    if (text.empty() || rec.getTextLine(text).text != "I love Aris") {
        throw std::runtime_error("Invalid OCR reference");
    }
    cv::Mat number(48, 160, CV_8UC3, cv::Scalar::all(255));
    cv::putText(number, "12345", {16, 36}, cv::FONT_HERSHEY_SIMPLEX, 1.1, cv::Scalar::all(0), 2, cv::LINE_AA);
    std::vector<std::size_t> indexes;
    digits.getTextIndexes({"0", "1", "2", "3", "4", "5", "6", "7", "8", "9"}, indexes);
    cv::Mat page(640, 1120, CV_8UC3, cv::Scalar::all(255));
    text.copyTo(page(cv::Rect(128, 128, text.cols, text.rows)));
    const auto scale = baas::getScaleParam(page, 1120);
    cv::Mat scene(720, 1280, CV_8UC3);
    cv::RNG rng(20261216);
    rng.fill(scene, cv::RNG::UNIFORM, 0, 256);

    ImageRing lines(text, 13);
    ImageRing slots(number, 16);
    ImageRing pages(page);
    ImageRing frames(scene);
    const auto recognize = [&](bool cold) {
        return rec.getTextLine(lines.next(cold)).text;
    };
    const auto read_digits = [&](const cv::Mat& image) {
        return digits.getTextLine(image, indexes).text;
    };
    const auto detect = [&](bool cold) {
        return det.getTextBoxes(pages.next(cold), scale, 0.5f, 0.3f, 1.6f).size();
    };
    const auto locate = [&](bool cold) {
        baas::yolo_res output;
        yolo.run_session(frames.next(cold), output, baas::GROUP_NMS);
        return output.results.size();
    };
    const auto expected_boxes = detect(false);
    const auto expected_objects = locate(false);
    if (!expected_boxes || recognize(true) != "I love Aris" || read_digits(slots.next(true)) != "12345" ||
        detect(true) != expected_boxes || locate(true) != expected_objects) {
        throw std::runtime_error("Hot/cold inference parity failed");
    }

    baas::ThreadPool workers(4);
    workers.init();
    const auto ocr_round = [&](bool cold) {
        auto boxes = workers.submit(detect, cold);
        auto line = workers.submit(recognize, cold);
        auto value = workers.submit(read_digits, slots.next(cold));
        return boxes.get() + line.get().size() + value.get().size();
    };
    const auto battle_round = [&](bool cold) {
        auto objects = workers.submit(locate, cold);
        auto health = workers.submit(read_digits, slots.next(cold));
        auto clock = workers.submit(read_digits, slots.next(cold));
        auto cost = workers.submit(read_digits, slots.next(cold));
        return objects.get() + health.get().size() + clock.get().size() + cost.get().size();
    };
    if (ocr_round(false) != expected_boxes + std::string("I love Aris").size() + 5 ||
        battle_round(true) != expected_objects + 15) {
        throw std::runtime_error("Concurrent inference parity failed");
    }

    benchmark::AddCustomContext("revision", BAAS_BENCHMARK_REVISION);
    benchmark::AddCustomContext("onnxruntime", Ort::GetVersionString());
    benchmark::AddCustomContext("opencv", CV_VERSION);
    benchmark::AddCustomContext("opencv_cpu", cv::getCPUFeaturesLine());
    benchmark::AddCustomContext("provider", "CPU FP32");
    benchmark::AddCustomContext("requested_threads", std::to_string(options.num_thread));
    benchmark::AddCustomContext("yolo_arena", options.enable_cpu_memory_arena ? "on" : "off");
    benchmark::AddCustomContext("cv_settings", "optimized, 1 thread, OpenCL off");
    benchmark::AddCustomContext("cache", "single input or rotating >128 MiB per source");
    benchmark::AddCustomContext("inputs", "en-us.png, 12345, 1120x640 DET, 1280x720 YOLO seed 20261216");
    benchmark::AddCustomContext("det_boxes", std::to_string(expected_boxes));
    benchmark::AddCustomContext("yolo_boxes", std::to_string(expected_objects));
    measure("REC", recognize);
    measure("Digits", [&](bool cold) { return read_digits(slots.next(cold)); });
    measure("DbNet", detect);
    measure("YOLO", locate);
    measure("OCR3", ocr_round);
    measure("Battle4", battle_round);
    benchmark::RunSpecifiedBenchmarks();
    benchmark::Shutdown();
}

} // namespace

int main(int argc, char** argv)
{
    try {
        if (argc < 2) {
            throw std::invalid_argument("Supply the resource directory before benchmark flags");
        }
        const std::filesystem::path resources(argv[1]);
        std::move(argv + 2, argv + argc + 1, argv + 1);
        --argc;
        benchmark::Initialize(&argc, argv);
        if (benchmark::ReportUnrecognizedArguments(argc, argv)) {
            return 2;
        }
        baas::BAASLogConfig log_cfg;
        log_cfg.mode = baas::BAASLogMode::NULL_SINK;
        log_cfg.sweep_on_init = false;
        baas::BAASLogSystemGuard log_guard(log_cfg);
        cv::setNumThreads(1);
        cv::ocl::setUseOpenCL(false);
        if (!cv::useOptimized() || cv::getNumThreads() != 1 || cv::ocl::useOpenCL()) {
            throw std::runtime_error("Unexpected OpenCV runtime settings");
        }
        run(resources);
        return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
