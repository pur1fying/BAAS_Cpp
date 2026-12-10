#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include <benchmark/benchmark.h>
#include <opencv2/core.hpp>
#include <opencv2/core/utility.hpp>
#include <opencv2/imgproc.hpp>

#include "BAASImageResource.h"
#include "BAASLogger.h"
#include "ScreenshotFrame.h"
#include "device/NemuPixelConvert.h"
#include "utils/BAASImageUtil.h"

namespace {

constexpr int kColdPool720Count = 40;  // 40 * 1280 * 720 * 4 ~= 147 MiB > 64 MiB LLC
constexpr int kColdPool1080Count = 18; // 18 * 1920 * 1080 * 4 ~= 149 MiB > 64 MiB LLC

struct BenchmarkOptions {
    std::optional<int> pin_core;
};

struct AlignedRgbaBuffer {
    std::vector<std::uint8_t> data;
    int width = 0;
    int height = 0;
};

struct BenchmarkFixture {
    std::vector<AlignedRgbaBuffer> rgba_720_pool;
    std::vector<AlignedRgbaBuffer> rgba_1080_pool;
    cv::Mat bgr_720_sample;
    cv::Mat bgr_1080_sample;
    baas::BAASImage filter_template;
    cv::Mat filter_roi_sample;
};

BenchmarkFixture& fixture()
{
    static BenchmarkFixture instance;
    return instance;
}

template <typename BenchmarkPtr>
BenchmarkPtr attach_percentiles(BenchmarkPtr b)
{
    return b->ComputeStatistics(
                    "p50",
                    [](const std::vector<double>& v) -> double {
                        if (v.empty()) {
                            return 0.0;
                        }
                        auto s = v;
                        std::sort(s.begin(), s.end());
                        return s[static_cast<std::size_t>(std::floor(0.50 * static_cast<double>(s.size() - 1)))];
                    }
            )
            ->ComputeStatistics(
                    "p95",
                    [](const std::vector<double>& v) -> double {
                        if (v.empty()) {
                            return 0.0;
                        }
                        auto s = v;
                        std::sort(s.begin(), s.end());
                        return s[static_cast<std::size_t>(std::floor(0.95 * static_cast<double>(s.size() - 1)))];
                    }
            )
            ->ComputeStatistics(
                    "p99",
                    [](const std::vector<double>& v) -> double {
                        if (v.empty()) {
                            return 0.0;
                        }
                        auto s = v;
                        std::sort(s.begin(), s.end());
                        return s[static_cast<std::size_t>(std::floor(0.99 * static_cast<double>(s.size() - 1)))];
                    }
            );
}

AlignedRgbaBuffer make_synthetic_rgba(
        int width,
        int height,
        std::uint32_t seed
)
{
    AlignedRgbaBuffer out;
    out.width = width;
    out.height = height;
    out.data.resize(static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 4ULL);
    std::uint32_t state = seed * 2654435761U + 17U;
    for (std::size_t i = 0; i < out.data.size(); ++i) {
        state = state * 1664525U + 1013904223U;
        out.data[i] = static_cast<std::uint8_t>((state >> 24U) & 0xFFU);
    }
    return out;
}

void init_fixture()
{
    auto& fx = fixture();
    fx.rgba_720_pool.reserve(kColdPool720Count);
    for (int i = 0; i < kColdPool720Count; ++i) {
        fx.rgba_720_pool.push_back(make_synthetic_rgba(1280, 720, static_cast<std::uint32_t>(100 + i)));
    }
    fx.rgba_1080_pool.reserve(kColdPool1080Count);
    for (int i = 0; i < kColdPool1080Count; ++i) {
        fx.rgba_1080_pool.push_back(make_synthetic_rgba(1920, 1080, static_cast<std::uint32_t>(500 + i)));
    }

    baas::rgba_bottom_up_to_bgr_top_down(fx.rgba_720_pool[0].data.data(), 1280, 720, fx.bgr_720_sample);
    baas::rgba_bottom_up_to_bgr_top_down(fx.rgba_1080_pool[0].data.data(), 1920, 1080, fx.bgr_1080_sample);

    // Build a realistic 120x80 template with ~35% masked black pixels for Group C benchmark.
    fx.filter_template = baas::BAASImage(100, 100, 220, 180, 0);
    fx.filter_template.image = cv::Mat::zeros(80, 120, CV_8UC3);
    for (int y = 0; y < 80; ++y) {
        for (int x = 0; x < 120; ++x) {
            if (((x + y) % 3) != 0) {
                fx.filter_template.image.at<cv::Vec3b>(y, x) = cv::Vec3b(
                        static_cast<std::uint8_t>(40 + (x * 7) % 180),
                        static_cast<std::uint8_t>(50 + (y * 9) % 180),
                        static_cast<std::uint8_t>(60 + ((x + y) * 5) % 180)
                );
            }
        }
    }
    fx.filter_template.mean_rgb = baas::BAASImageUtil::get_mean_rgb(fx.filter_template.image);
    baas::BAASImageUtil::gen_not_black_region_mask(fx.filter_template.image, fx.filter_template.non_black_mask);
    fx.filter_template.non_black_mean_rgb =
            baas::BAASImageUtil::get_region_not_black_mean_rgb(fx.filter_template.image);
    fx.filter_template.has_non_black_cache = true;
    fx.filter_roi_sample = fx.filter_template.image.clone();
}

void validate_all_before_after_equivalence()
{
    const auto& fx = fixture();

    auto check_size = [](const AlignedRgbaBuffer& src, const std::string& label) {
        cv::Mat raw(src.height, src.width, CV_8UC4, const_cast<std::uint8_t*>(src.data.data()));
        cv::Mat legacy;
        cv::cvtColor(raw, legacy, cv::COLOR_BGRA2RGB);
        cv::flip(legacy, legacy, 0);
        cv::Mat legacy_cloned = legacy.clone();

        const std::size_t expected_bytes =
                static_cast<std::size_t>(src.width) * static_cast<std::size_t>(src.height) * 3ULL;

        cv::Mat scalar_out;
        baas::rgba_bottom_up_to_bgr_top_down_scalar(src.data.data(), src.width, src.height, scalar_out);
        if (std::memcmp(scalar_out.data, legacy_cloned.data, expected_bytes) != 0) {
            throw std::runtime_error("Scalar conversion mismatch on " + label);
        }

        cv::Mat simd128_out;
        baas::rgba_bottom_up_to_bgr_top_down_simd128(src.data.data(), src.width, src.height, simd128_out);
        if (std::memcmp(simd128_out.data, legacy_cloned.data, expected_bytes) != 0) {
            throw std::runtime_error("SIMD128 conversion mismatch on " + label);
        }

#ifdef BAAS_NEMU_HAS_AVX2
        if (cv::checkHardwareSupport(CV_CPU_AVX2)) {
            cv::Mat avx2_out;
            baas::rgba_bottom_up_to_bgr_top_down_avx2(src.data.data(), src.width, src.height, avx2_out);
            if (std::memcmp(avx2_out.data, legacy_cloned.data, expected_bytes) != 0) {
                throw std::runtime_error("AVX2 conversion mismatch on " + label);
            }
        }
#endif
    };

    check_size(fx.rgba_720_pool[0], "1280x720");
    check_size(fx.rgba_1080_pool[0], "1920x1080");

    // Odd non-aligned sizes tail-element gate.
    for (const auto& [w, h] : std::vector<std::pair<int, int>>{{1, 1}, {7, 5}, {17, 13}, {33, 9}}) {
        check_size(make_synthetic_rgba(w, h, 999), std::to_string(w) + "x" + std::to_string(h));
    }

    // Group B equivalence: lazy canonical_1280 matches direct INTER_AREA resize.
    cv::Mat expected_1280;
    cv::resize(fx.bgr_1080_sample, expected_1280, cv::Size(1280, 720), 0.0, 0.0, cv::INTER_AREA);
    const baas::ScreenshotFrame hd_frame = baas::ScreenshotFrame::from_mat(fx.bgr_1080_sample, 1, 0);
    const cv::Mat& lazy_1280 = hd_frame.canonical_1280();
    if (lazy_1280.cols != 1280 || lazy_1280.rows != 720 ||
        std::memcmp(lazy_1280.data, expected_1280.data, 1280ULL * 720ULL * 3ULL) != 0) {
        throw std::runtime_error("ScreenshotFrame canonical_1280 equivalence check failed");
    }

    // Group C equivalence: precomputed template non-black mask & mean match dynamic computation.
    cv::Mat dyn_mask;
    baas::BAASImageUtil::gen_not_black_region_mask(fx.filter_template.image, dyn_mask);
    const cv::Vec3b dyn_mean = baas::BAASImageUtil::get_region_not_black_mean_rgb(fx.filter_template.image);
    if (std::memcmp(dyn_mask.data, fx.filter_template.non_black_mask.data, dyn_mask.total()) != 0 ||
        dyn_mean != fx.filter_template.non_black_mean_rgb) {
        throw std::runtime_error("FilterRGB template precomputed cache equivalence check failed");
    }

    std::cout << "[Correctness Gate] Group A (720p/1080p/odd SIMD vs OpenCV), Group B (Plan B canonical_1280), "
              << "Group C (FilterRGB cache) PASSED.\n\n";
}

// ---------- Group A: Nemu screenshot post-processing (Before vs After) ----------

enum class ConvertMode {
    BEFORE_LEGACY_OPENCV_CLONE,
    AFTER_POOL_SCALAR,
    AFTER_POOL_SIMD128,
    AFTER_POOL_AVX2,
    AFTER_POOL_DISPATCH
};

void run_group_a(
        benchmark::State& state,
        const std::vector<AlignedRgbaBuffer>& pool,
        bool cold_cache,
        ConvertMode mode
)
{
    const int width = pool[0].width;
    const int height = pool[0].height;
    const std::size_t count = cold_cache ? pool.size() : 1ULL;

    baas::FramePool frame_pool(4);
    cv::Mat legacy_staging;
    std::size_t idx = 0;

    for (auto _ : state) {
        const auto& src = pool[idx];
        idx = (idx + 1ULL) % count;

        if (mode == ConvertMode::BEFORE_LEGACY_OPENCV_CLONE) {
            cv::Mat raw(height, width, CV_8UC4, const_cast<std::uint8_t*>(src.data.data()));
            cv::cvtColor(raw, legacy_staging, cv::COLOR_BGRA2RGB);
            cv::flip(legacy_staging, legacy_staging, 0);
            cv::Mat output = legacy_staging.clone();
            benchmark::DoNotOptimize(output.data);
            benchmark::ClobberMemory();
        } else {
            cv::Mat slot = frame_pool.acquire(height, width, CV_8UC3);
            switch (mode) {
                case ConvertMode::AFTER_POOL_SCALAR:
                    baas::rgba_bottom_up_to_bgr_top_down_scalar(src.data.data(), width, height, slot);
                    break;
                case ConvertMode::AFTER_POOL_SIMD128:
                    baas::rgba_bottom_up_to_bgr_top_down_simd128(src.data.data(), width, height, slot);
                    break;
                case ConvertMode::AFTER_POOL_AVX2:
#ifdef BAAS_NEMU_HAS_AVX2
                    baas::rgba_bottom_up_to_bgr_top_down_avx2(src.data.data(), width, height, slot);
#else
                    baas::rgba_bottom_up_to_bgr_top_down_simd128(src.data.data(), width, height, slot);
#endif
                    break;
                case ConvertMode::AFTER_POOL_DISPATCH:
                    baas::rgba_bottom_up_to_bgr_top_down(src.data.data(), width, height, slot);
                    break;
                case ConvertMode::BEFORE_LEGACY_OPENCV_CLONE:
                    break;
            }
            const baas::ScreenshotFrame published =
                    baas::ScreenshotFrame::from_published(frame_pool.publish(std::move(slot)), 1, 0);
            benchmark::DoNotOptimize(published.native().data);
            benchmark::ClobberMemory();
        }
    }
    state.SetBytesProcessed(
            static_cast<std::int64_t>(state.iterations()) *
            static_cast<std::int64_t>(width) * static_cast<std::int64_t>(height) * 7LL
    );
}

// ---------- Group B: 1080p multi-feature round (Before repeat clone+resize vs After Plan B lazy canonical) ----------

void bm_group_b_before_1080p_multi_feature(benchmark::State& state)
{
    const auto& fx = fixture();
    constexpr int kTemplateChecksPerFrame = 4;
    for (auto _ : state) {
        // Legacy AutoFight path cloned full 1080p frame per round, and each MatchTemplateFeature
        // independently cloned + resized 1080p -> 1280x720.
        cv::Mat round_copy = fx.bgr_1080_sample.clone();
        std::uint64_t checksum = 0;
        for (int i = 0; i < kTemplateChecksPerFrame; ++i) {
            cv::Mat temp = round_copy.clone();
            baas::BAASImageUtil::resize(temp, temp, 1280, 720);
            checksum += temp.at<cv::Vec3b>(100, 100)[0];
        }
        benchmark::DoNotOptimize(checksum);
        benchmark::ClobberMemory();
    }
}

void bm_group_b_after_1080p_plan_b_lazy(benchmark::State& state)
{
    const auto& fx = fixture();
    constexpr int kTemplateChecksPerFrame = 4;
    auto native_pool = std::make_shared<baas::FramePool>(4);
    auto canon_pool = std::make_shared<baas::FramePool>(4);
    const auto native_owner = std::make_shared<const cv::Mat>(fx.bgr_1080_sample);
    (void)native_pool;

    for (auto _ : state) {
        // Plan B: zero AutoFight full-frame clone; canonical_1280 resized ONCE and pooled across all 4 checks.
        const baas::ScreenshotFrame frame =
                baas::ScreenshotFrame::from_published(native_owner, 1, 0, canon_pool);
        std::uint64_t checksum = 0;
        for (int i = 0; i < kTemplateChecksPerFrame; ++i) {
            const cv::Mat& c = frame.canonical_1280();
            checksum += c.at<cv::Vec3b>(100, 100)[0];
        }
        benchmark::DoNotOptimize(checksum);
        benchmark::ClobberMemory();
    }
}

void bm_group_b_after_720p_zero_copy(benchmark::State& state)
{
    const auto& fx = fixture();
    constexpr int kTemplateChecksPerFrame = 4;
    const auto native_owner = std::make_shared<const cv::Mat>(fx.bgr_720_sample);
    for (auto _ : state) {
        const baas::ScreenshotFrame frame = baas::ScreenshotFrame::from_published(native_owner, 1, 0);
        std::uint64_t checksum = 0;
        for (int i = 0; i < kTemplateChecksPerFrame; ++i) {
            const cv::Mat& c = frame.canonical_1280();
            checksum += c.at<cv::Vec3b>(100, 100)[0];
        }
        benchmark::DoNotOptimize(checksum);
        benchmark::ClobberMemory();
    }
}

// ---------- Group C: FilterRGBMatchTemplateFeature static template precomputation ----------

void bm_group_c_before_dynamic_template_mask(benchmark::State& state)
{
    const auto& fx = fixture();
    for (auto _ : state) {
        cv::Mat mask;
        cv::Mat filtered;
        baas::BAASImageUtil::gen_not_black_region_mask(fx.filter_template.image, mask);
        cv::bitwise_and(fx.filter_roi_sample, fx.filter_roi_sample, filtered, mask);
        const cv::Vec3b crop_mean = baas::BAASImageUtil::get_region_not_black_mean_rgb(filtered);
        const cv::Vec3b tmpl_mean = baas::BAASImageUtil::get_region_not_black_mean_rgb(fx.filter_template.image);
        const cv::Vec3b diff = baas::BAASImageUtil::calc_abs_diff(crop_mean, tmpl_mean);
        benchmark::DoNotOptimize(diff);
        benchmark::ClobberMemory();
    }
}

void bm_group_c_after_precomputed_template_mask(benchmark::State& state)
{
    const auto& fx = fixture();
    for (auto _ : state) {
        cv::Mat filtered;
        cv::bitwise_and(fx.filter_roi_sample, fx.filter_roi_sample, filtered, fx.filter_template.non_black_mask);
        const cv::Vec3b crop_mean = baas::BAASImageUtil::get_region_not_black_mean_rgb(filtered);
        const cv::Vec3b diff = baas::BAASImageUtil::calc_abs_diff(crop_mean, fx.filter_template.non_black_mean_rgb);
        benchmark::DoNotOptimize(diff);
        benchmark::ClobberMemory();
    }
}

void register_benchmarks()
{
    const auto& fx = fixture();
    auto reg_a = [&](const std::string& name, const std::vector<AlignedRgbaBuffer>& pool, bool cold, ConvertMode mode) {
        attach_percentiles(
                benchmark::RegisterBenchmark(name.c_str(), [&pool, cold, mode](benchmark::State& st) {
                    run_group_a(st, pool, cold, mode);
                })
        )->Unit(benchmark::kMicrosecond);
    };

    // Group A - 720p Hot & Cold Cache
    reg_a("GroupA_720p_Hot/Before_CvtColor_Flip_Clone", fx.rgba_720_pool, false, ConvertMode::BEFORE_LEGACY_OPENCV_CLONE);
    reg_a("GroupA_720p_Hot/After_Pool_Scalar", fx.rgba_720_pool, false, ConvertMode::AFTER_POOL_SCALAR);
    reg_a("GroupA_720p_Hot/After_Pool_SIMD128", fx.rgba_720_pool, false, ConvertMode::AFTER_POOL_SIMD128);
#ifdef BAAS_NEMU_HAS_AVX2
    if (cv::checkHardwareSupport(CV_CPU_AVX2)) {
        reg_a("GroupA_720p_Hot/After_Pool_AVX2", fx.rgba_720_pool, false, ConvertMode::AFTER_POOL_AVX2);
    }
#endif
    reg_a("GroupA_720p_Cold/Before_CvtColor_Flip_Clone", fx.rgba_720_pool, true, ConvertMode::BEFORE_LEGACY_OPENCV_CLONE);
    reg_a("GroupA_720p_Cold/After_Pool_Scalar", fx.rgba_720_pool, true, ConvertMode::AFTER_POOL_SCALAR);
    reg_a("GroupA_720p_Cold/After_Pool_SIMD128", fx.rgba_720_pool, true, ConvertMode::AFTER_POOL_SIMD128);
#ifdef BAAS_NEMU_HAS_AVX2
    if (cv::checkHardwareSupport(CV_CPU_AVX2)) {
        reg_a("GroupA_720p_Cold/After_Pool_AVX2", fx.rgba_720_pool, true, ConvertMode::AFTER_POOL_AVX2);
    }
#endif

    // Group A - 1080p Hot & Cold Cache
    reg_a("GroupA_1080p_Hot/Before_CvtColor_Flip_Clone", fx.rgba_1080_pool, false, ConvertMode::BEFORE_LEGACY_OPENCV_CLONE);
    reg_a("GroupA_1080p_Hot/After_Pool_SIMD128", fx.rgba_1080_pool, false, ConvertMode::AFTER_POOL_SIMD128);
#ifdef BAAS_NEMU_HAS_AVX2
    if (cv::checkHardwareSupport(CV_CPU_AVX2)) {
        reg_a("GroupA_1080p_Hot/After_Pool_AVX2", fx.rgba_1080_pool, false, ConvertMode::AFTER_POOL_AVX2);
    }
#endif
    reg_a("GroupA_1080p_Cold/Before_CvtColor_Flip_Clone", fx.rgba_1080_pool, true, ConvertMode::BEFORE_LEGACY_OPENCV_CLONE);
    reg_a("GroupA_1080p_Cold/After_Pool_SIMD128", fx.rgba_1080_pool, true, ConvertMode::AFTER_POOL_SIMD128);
#ifdef BAAS_NEMU_HAS_AVX2
    if (cv::checkHardwareSupport(CV_CPU_AVX2)) {
        reg_a("GroupA_1080p_Cold/After_Pool_AVX2", fx.rgba_1080_pool, true, ConvertMode::AFTER_POOL_AVX2);
    }
#endif

    // Group B - 1080p Multi-Feature Round (Before vs Plan B)
    attach_percentiles(benchmark::RegisterBenchmark(
            "GroupB_1080p_4Features/Before_Clone_RepeatResize", bm_group_b_before_1080p_multi_feature))
            ->Unit(benchmark::kMicrosecond);
    attach_percentiles(benchmark::RegisterBenchmark(
            "GroupB_1080p_4Features/After_PlanB_LazyCanonical_Pooled", bm_group_b_after_1080p_plan_b_lazy))
            ->Unit(benchmark::kMicrosecond);
    attach_percentiles(benchmark::RegisterBenchmark(
            "GroupB_720p_4Features/After_PlanB_ZeroCopy", bm_group_b_after_720p_zero_copy))
            ->Unit(benchmark::kMicrosecond);

    // Group C - FilterRGB template static cache
    attach_percentiles(benchmark::RegisterBenchmark(
            "GroupC_FilterRGB_Template/Before_DynamicMaskAndMean", bm_group_c_before_dynamic_template_mask))
            ->Unit(benchmark::kMicrosecond);
    attach_percentiles(benchmark::RegisterBenchmark(
            "GroupC_FilterRGB_Template/After_PrecomputedCache", bm_group_c_after_precomputed_template_mask))
            ->Unit(benchmark::kMicrosecond);
}

BenchmarkOptions parse_custom_args(
        int& argc,
        char** argv
)
{
    BenchmarkOptions opts;
    std::vector<char*> remaining;
    remaining.reserve(static_cast<std::size_t>(argc));
    remaining.push_back(argv[0]);

    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg.rfind("--pin_core=", 0) == 0) {
            opts.pin_core = std::stoi(arg.substr(11));
        } else {
            remaining.push_back(argv[i]);
        }
    }

    argc = static_cast<int>(remaining.size());
    for (int i = 0; i < argc; ++i) {
        argv[i] = remaining[static_cast<std::size_t>(i)];
    }
    return opts;
}

} // namespace

int main(
        int argc,
        char** argv
)
{
    try {
        baas::BAASLogger::set_global_mode(baas::LoggerMode::NULL_SINK);
        const BenchmarkOptions opts = parse_custom_args(argc, argv);

#ifdef _WIN32
        if (opts.pin_core.has_value()) {
            const DWORD_PTR mask = static_cast<DWORD_PTR>(1ULL << opts.pin_core.value());
            SetThreadAffinityMask(GetCurrentThread(), mask);
            std::cout << "[Affinity] Pinned main thread to logical core " << opts.pin_core.value()
                      << " (current processor=" << GetCurrentProcessorNumber() << ")\n";
        }
#endif

        cv::setNumThreads(1);
        std::cout << "=== BAAS Nemu & ScreenshotFrame Before/After Benchmark ===\n"
                  << "OpenCV version:     " << CV_VERSION << "\n"
                  << "useOptimized(SIMD): " << (cv::useOptimized() ? "ON" : "OFF") << "\n"
                  << "CPU features:       " << cv::getCPUFeaturesLine() << "\n"
                  << "CV threads locked:  " << cv::getNumThreads() << "\n"
                  << "AVX2 hardware:      " << (cv::checkHardwareSupport(CV_CPU_AVX2) ? "YES" : "NO") << "\n\n";

        init_fixture();
        validate_all_before_after_equivalence();

        register_benchmarks();
        benchmark::Initialize(&argc, argv);
        if (benchmark::ReportUnrecognizedArguments(argc, argv)) {
            return 1;
        }
        benchmark::RunSpecifiedBenchmarks();
        benchmark::Shutdown();
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "baas_nemu_convert_benchmark failed: " << e.what() << "\n";
        return 1;
    }
}
