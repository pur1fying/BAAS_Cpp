#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <optional>
#include <random>
#include <stdexcept>
#include <string>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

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

double compute_percentile(const std::vector<double>& values, double p)
{
    if (values.empty()) {
        return 0.0;
    }
    std::vector<double> sorted = values;
    std::sort(sorted.begin(), sorted.end());
    const std::size_t idx = (std::min)(
            sorted.size() - 1,
            static_cast<std::size_t>(std::floor(static_cast<double>(sorted.size() - 1) * p))
    );
    return sorted[idx];
}

template <typename BenchmarkPtr>
BenchmarkPtr attach_percentiles(BenchmarkPtr b)
{
    return b->ComputeStatistics("p50", [](const std::vector<double>& v) { return compute_percentile(v, 0.50); })
            ->ComputeStatistics("p95", [](const std::vector<double>& v) { return compute_percentile(v, 0.95); })
            ->ComputeStatistics("p99", [](const std::vector<double>& v) { return compute_percentile(v, 0.99); });
}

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

template <typename T>
class BufferRing {
public:
    explicit BufferRing(const std::vector<T>& sample)
    {
        const std::size_t sample_bytes = sample.size() * sizeof(T);
        const std::size_t count = static_cast<std::size_t>((128ULL << 20) / sample_bytes + 1ULL);
        buffers_.reserve(count);
        for (std::size_t i = 0; i < count; ++i) {
            buffers_.push_back(sample);
        }
    }

    const std::vector<T>& next(bool cold)
    {
        if (cold) {
            cursor_ = (cursor_ + 1) % buffers_.size();
        }
        return buffers_[cold ? cursor_ : 0];
    }

private:
    std::vector<std::vector<T>> buffers_;
    std::size_t cursor_ = 0;
};

template <typename Work>
void measure(
        const std::string& name,
        Work work,
        benchmark::TimeUnit unit = benchmark::kMillisecond
)
{
    for (const bool cold : {false, true}) {
        const std::string label = name + (cold ? "/Cold" : "/Hot");
        attach_percentiles(benchmark::RegisterBenchmark(label.c_str(), [work, cold](benchmark::State& state) {
            for (auto _ : state) {
                auto result = work(cold);
                benchmark::DoNotOptimize(result);
                benchmark::ClobberMemory();
            }
        }))->UseRealTime()->Unit(unit);
    }
}

cv::Mat make_yolo_output_tensor(int class_count, int proposals, int active_boxes, std::uint32_t seed)
{
    cv::Mat tensor(4 + class_count, proposals, CV_32F, cv::Scalar(0.05f));
    std::mt19937 rng(seed);
    std::uniform_real_distribution<float> pos_dist(40.0f, 600.0f);
    std::uniform_real_distribution<float> size_dist(24.0f, 96.0f);
    std::uniform_real_distribution<float> score_dist(0.62f, 0.98f);
    std::uniform_int_distribution<int> cls_dist(0, class_count - 1);

    for (int col = 0; col < proposals; ++col) {
        tensor.at<float>(0, col) = 320.0f;
        tensor.at<float>(1, col) = 320.0f;
        tensor.at<float>(2, col) = 32.0f;
        tensor.at<float>(3, col) = 32.0f;
    }

    const int stride = (std::max)(1, proposals / (std::max)(1, active_boxes));
    for (int i = 0; i < active_boxes; ++i) {
        const int col = (i * stride) % proposals;
        tensor.at<float>(0, col) = pos_dist(rng);
        tensor.at<float>(1, col) = pos_dist(rng);
        tensor.at<float>(2, col) = size_dist(rng);
        tensor.at<float>(3, col) = size_dist(rng);
        const int cls = cls_dist(rng);
        tensor.at<float>(4 + cls, col) = score_dist(rng);
    }
    return tensor;
}

std::vector<float> make_ctc_scores(std::size_t timesteps, std::size_t class_count, std::uint32_t seed)
{
    std::vector<float> scores(timesteps * class_count, 0.0001f);
    std::mt19937 rng(seed);
    std::uniform_real_distribution<float> noise(0.0f, 0.05f);
    for (std::size_t t = 0; t < timesteps; ++t) {
        float* row = scores.data() + t * class_count;
        for (std::size_t c = 0; c < class_count; ++c) {
            row[c] = noise(rng);
        }
        const std::size_t peak_col = (t % 3 == 0) ? 0 : (1 + (t * 37) % (class_count - 1));
        row[peak_col] = 0.95f;
    }
    return scores;
}

void run_kernels()
{
    cv::Mat frame_720p(720, 1280, CV_8UC3);
    cv::RNG rng(20261227);
    rng.fill(frame_720p, cv::RNG::UNIFORM, 0, 256);

    cv::Mat rec_48x320(48, 320, CV_8UC3);
    rng.fill(rec_48x320, cv::RNG::UNIFORM, 0, 256);

    cv::Mat det_736x1280(736, 1280, CV_8UC3);
    rng.fill(det_736x1280, cv::RNG::UNIFORM, 0, 256);

    cv::Mat yolo_rgb_640(640, 640, CV_8UC3);
    rng.fill(yolo_rgb_640, cv::RNG::UNIFORM, 0, 256);

    const std::vector<cv::Point> box_axis = {{420, 310}, {620, 310}, {620, 342}, {420, 342}};
    const std::vector<cv::Point> box_rot = {{420, 320}, {613, 268}, {621, 299}, {428, 351}};

    const std::array<float, 3> rec_mean = {127.5f, 127.5f, 127.5f};
    const std::array<float, 3> rec_scale = {1.0f / 127.5f, 1.0f / 127.5f, 1.0f / 127.5f};
    const std::array<float, 3> det_mean = {0.485f * 255.0f, 0.456f * 255.0f, 0.406f * 255.0f};
    const std::array<float, 3> det_scale = {1.0f / 0.229f / 255.0f, 1.0f / 0.224f / 255.0f, 1.0f / 0.225f / 255.0f};

    constexpr std::size_t kCtcSteps = 80;
    constexpr std::size_t kCtcClasses = 6625;
    std::vector<std::string> ctc_keys(kCtcClasses, "A");
    ctc_keys[0] = "#";
    const std::vector<std::size_t> ctc_cands = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10};

    ImageRing frames_ring(frame_720p);
    ImageRing rec_ring(rec_48x320, 13);
    ImageRing det_ring(det_736x1280);
    ImageRing yolo_rgb_ring(yolo_rgb_640);
    ImageRing yolo_out_sparse_ring(make_yolo_output_tensor(17, 8400, 12, 101));
    ImageRing yolo_out_dense_ring(make_yolo_output_tensor(17, 8400, 500, 202));
    BufferRing<float> ctc_ring(make_ctc_scores(kCtcSteps, kCtcClasses, 303));

    baas::BAAS_Yolo_v8 yolo_pre;
    std::vector<float> ocr_buf;
    std::vector<float> yolo_fp32_buf;
    std::vector<Ort::Float16_t> yolo_fp16_buf;
    std::vector<baas::yolo_single_res> yolo_dets;
    cv::Mat yolo_canvas;

    // Sanity-check every kernel before measuring.
    const cv::Mat crop_check = baas::getRotateCropImage(frame_720p, box_axis);
    if (crop_check.cols != 200 || crop_check.rows != 32) {
        throw std::runtime_error("Kernel sanity check failed: getRotateCropImage");
    }
    baas::normalize_ocr_input(rec_ring.next(false), rec_mean, rec_scale, ocr_buf);
    baas::fill_yolo_blob(yolo_rgb_ring.next(false), yolo_fp32_buf);
    baas::fill_yolo_blob(yolo_rgb_ring.next(false), yolo_fp16_buf);
    baas::decode_yolo_output(yolo_out_sparse_ring.next(false), 17, 2.0f, 0.6f, 0.5f, baas::GROUP_NMS, yolo_dets);
    const auto ctc_check = baas::decode_ctc_scores(ctc_ring.next(false), kCtcClasses, ctc_keys, {});
    if (ocr_buf.empty() || yolo_fp32_buf.empty() || yolo_fp16_buf.empty() ||
        yolo_dets.empty() || ctc_check.text.empty()) {
        throw std::runtime_error("Kernel sanity check failed");
    }

    benchmark::AddCustomContext("revision", BAAS_BENCHMARK_REVISION);
    benchmark::AddCustomContext("opencv", CV_VERSION);
    benchmark::AddCustomContext("opencv_cpu", cv::getCPUFeaturesLine());
    benchmark::AddCustomContext("cv_settings", "optimized, 1 thread, OpenCL off");
    benchmark::AddCustomContext("cache", "single input or rotating >128 MiB per source");

    measure("Kernel_GetRotateCropImage/AxisAligned", [&](bool cold) {
        return baas::getRotateCropImage(frames_ring.next(cold), box_axis).total();
    }, benchmark::kMicrosecond);

    measure("Kernel_GetRotateCropImage/Rotated", [&](bool cold) {
        return baas::getRotateCropImage(frames_ring.next(cold), box_rot).total();
    }, benchmark::kMicrosecond);

    measure("Kernel_NormalizeOcrInput/Rec_48x320", [&](bool cold) {
        baas::normalize_ocr_input(rec_ring.next(cold), rec_mean, rec_scale, ocr_buf);
        return ocr_buf.size();
    }, benchmark::kMicrosecond);

    measure("Kernel_NormalizeOcrInput/Det_736x1280", [&](bool cold) {
        baas::normalize_ocr_input(det_ring.next(cold), det_mean, det_scale, ocr_buf);
        return ocr_buf.size();
    }, benchmark::kMicrosecond);

    measure("Kernel_FillYoloBlob/FP32_640x640", [&](bool cold) {
        baas::fill_yolo_blob(yolo_rgb_ring.next(cold), yolo_fp32_buf);
        return yolo_fp32_buf.size();
    }, benchmark::kMicrosecond);

    measure("Kernel_FillYoloBlob/FP16_640x640", [&](bool cold) {
        baas::fill_yolo_blob(yolo_rgb_ring.next(cold), yolo_fp16_buf);
        return yolo_fp16_buf.size();
    }, benchmark::kMicrosecond);

    measure("Kernel_YoloPreprocess/1280x720", [&](bool cold) {
        return yolo_pre.preprocess_input_image_with_scale(frames_ring.next(cold), yolo_canvas);
    }, benchmark::kMicrosecond);

    measure("Kernel_DecodeYoloOutput/Sparse12_GroupNms", [&](bool cold) {
        baas::decode_yolo_output(
                yolo_out_sparse_ring.next(cold), 17, 2.0f, 0.6f, 0.5f, baas::GROUP_NMS, yolo_dets
        );
        return yolo_dets.size();
    }, benchmark::kMicrosecond);

    measure("Kernel_DecodeYoloOutput/Dense500_GroupNms", [&](bool cold) {
        baas::decode_yolo_output(
                yolo_out_dense_ring.next(cold), 17, 2.0f, 0.6f, 0.5f, baas::GROUP_NMS, yolo_dets
        );
        return yolo_dets.size();
    }, benchmark::kMicrosecond);

    measure("Kernel_DecodeCtcScores/All_T80xC6625", [&](bool cold) {
        return baas::decode_ctc_scores(ctc_ring.next(cold), kCtcClasses, ctc_keys, {}).text.size();
    }, benchmark::kMicrosecond);

    measure("Kernel_DecodeCtcScores/Cand11_T80xC6625", [&](bool cold) {
        return baas::decode_ctc_scores(ctc_ring.next(cold), kCtcClasses, ctc_keys, ctc_cands).text.size();
    }, benchmark::kMicrosecond);

    benchmark::RunSpecifiedBenchmarks();
    benchmark::Shutdown();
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

struct InferenceBenchArgs {
    std::filesystem::path resources;
    std::optional<int> pin_core;
    bool kernels_only = false;
};

InferenceBenchArgs parse_inference_args(int& argc, char** argv)
{
    InferenceBenchArgs out;
    std::vector<char*> remaining;
    remaining.reserve(static_cast<std::size_t>(argc));
    remaining.push_back(argv[0]);

    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg.rfind("--pin_core=", 0) == 0) {
            out.pin_core = std::stoi(arg.substr(11));
        } else if (arg == "--kernels_only") {
            out.kernels_only = true;
        } else if (!arg.empty() && arg[0] != '-' && out.resources.empty()) {
            out.resources = arg;
        } else {
            remaining.push_back(argv[i]);
        }
    }

    argc = static_cast<int>(remaining.size());
    for (int i = 0; i < argc; ++i) {
        argv[i] = remaining[static_cast<std::size_t>(i)];
    }
    return out;
}

} // namespace

int main(int argc, char** argv)
{
    try {
        const InferenceBenchArgs args = parse_inference_args(argc, argv);
        if (!args.kernels_only && args.resources.empty()) {
            throw std::invalid_argument(
                    "Supply the resource directory before benchmark flags, or pass --kernels_only"
            );
        }
#ifdef _WIN32
        if (args.pin_core.has_value()) {
            const DWORD_PTR mask = static_cast<DWORD_PTR>(1ULL << args.pin_core.value());
            SetThreadAffinityMask(GetCurrentThread(), mask);
        }
#endif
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
        if (args.kernels_only) {
            run_kernels();
        } else {
            run(args.resources);
        }
        return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
