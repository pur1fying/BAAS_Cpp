#include "yolo/BAAS_yolo.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <exception>
#include <fstream>
#include <limits>
#include <sstream>
#include <type_traits>

#include <opencv2/core/hal/intrin.hpp>
#include <opencv2/imgproc.hpp>

#include "BAASExceptions.h"
#include "log/BAASModuleLogger.h"
#include "utils/BAASImageUtil.h"
#include "utils/BAASTextUtil.h"

BAAS_NAMESPACE_BEGIN

namespace {

const auto kLog = baas_get_logger("yolo");

double current_time_ms() noexcept
{
    return static_cast<double>(cv::getTickCount()) / cv::getTickFrequency() * 1000.0;
}

inline void store_scaled_u8_vec_f32(
        const cv::v_uint8& v,
        const cv::v_float32& v_scale,
        float* dst,
        int f_lanes
) noexcept
{
    cv::v_uint16 lo16;
    cv::v_uint16 hi16;
    cv::v_expand(v, lo16, hi16);

    cv::v_uint32 u0;
    cv::v_uint32 u1;
    cv::v_uint32 u2;
    cv::v_uint32 u3;
    cv::v_expand(lo16, u0, u1);
    cv::v_expand(hi16, u2, u3);

    cv::v_store(dst, cv::v_mul(cv::v_cvt_f32(cv::v_reinterpret_as_s32(u0)), v_scale));
    cv::v_store(dst + f_lanes, cv::v_mul(cv::v_cvt_f32(cv::v_reinterpret_as_s32(u1)), v_scale));
    cv::v_store(dst + 2 * f_lanes, cv::v_mul(cv::v_cvt_f32(cv::v_reinterpret_as_s32(u2)), v_scale));
    cv::v_store(dst + 3 * f_lanes, cv::v_mul(cv::v_cvt_f32(cv::v_reinterpret_as_s32(u3)), v_scale));
}

template <bool SwapRB>
void pack_3ch_row_f32(
        const std::uint8_t* src_row,
        std::size_t pixel_count,
        float* dst0,
        float* dst1,
        float* dst2
) noexcept
{
    constexpr float kInv255 = static_cast<float>(1.0 / 255.0);
    const std::size_t u8_lanes = static_cast<std::size_t>(cv::VTraits<cv::v_uint8>::vlanes());
    const int f_lanes = cv::VTraits<cv::v_float32>::vlanes();
    const cv::v_float32 v_scale = cv::vx_setall_f32(kInv255);

    std::size_t x = 0;
    for (; x + u8_lanes <= pixel_count; x += u8_lanes) {
        cv::v_uint8 v0;
        cv::v_uint8 v1;
        cv::v_uint8 v2;
        cv::v_load_deinterleave(src_row + x * 3, v0, v1, v2);
        if constexpr (SwapRB) {
            store_scaled_u8_vec_f32(v2, v_scale, dst0 + x, f_lanes);
            store_scaled_u8_vec_f32(v1, v_scale, dst1 + x, f_lanes);
            store_scaled_u8_vec_f32(v0, v_scale, dst2 + x, f_lanes);
        } else {
            store_scaled_u8_vec_f32(v0, v_scale, dst0 + x, f_lanes);
            store_scaled_u8_vec_f32(v1, v_scale, dst1 + x, f_lanes);
            store_scaled_u8_vec_f32(v2, v_scale, dst2 + x, f_lanes);
        }
    }

    for (; x < pixel_count; ++x) {
        const std::size_t off = x * 3;
        if constexpr (SwapRB) {
            dst0[x] = static_cast<float>(src_row[off + 2]) * kInv255;
            dst1[x] = static_cast<float>(src_row[off + 1]) * kInv255;
            dst2[x] = static_cast<float>(src_row[off + 0]) * kInv255;
        } else {
            dst0[x] = static_cast<float>(src_row[off + 0]) * kInv255;
            dst1[x] = static_cast<float>(src_row[off + 1]) * kInv255;
            dst2[x] = static_cast<float>(src_row[off + 2]) * kInv255;
        }
    }
}

template <typename Scalar>
void pack_1ch_row(
        const std::uint8_t* src_row,
        std::size_t pixel_count,
        Scalar* dst0,
        Scalar* dst1,
        Scalar* dst2
)
{
    if constexpr (std::is_same_v<Scalar, float>) {
        constexpr float kInv255 = static_cast<float>(1.0 / 255.0);
        const std::size_t u8_lanes = static_cast<std::size_t>(cv::VTraits<cv::v_uint8>::vlanes());
        const int f_lanes = cv::VTraits<cv::v_float32>::vlanes();
        const cv::v_float32 v_scale = cv::vx_setall_f32(kInv255);

        std::size_t x = 0;
        for (; x + u8_lanes <= pixel_count; x += u8_lanes) {
            const cv::v_uint8 v = cv::vx_load(src_row + x);
            cv::v_uint16 lo16;
            cv::v_uint16 hi16;
            cv::v_expand(v, lo16, hi16);

            cv::v_uint32 u0;
            cv::v_uint32 u1;
            cv::v_uint32 u2;
            cv::v_uint32 u3;
            cv::v_expand(lo16, u0, u1);
            cv::v_expand(hi16, u2, u3);

            const cv::v_float32 f0 = cv::v_mul(cv::v_cvt_f32(cv::v_reinterpret_as_s32(u0)), v_scale);
            const cv::v_float32 f1 = cv::v_mul(cv::v_cvt_f32(cv::v_reinterpret_as_s32(u1)), v_scale);
            const cv::v_float32 f2 = cv::v_mul(cv::v_cvt_f32(cv::v_reinterpret_as_s32(u2)), v_scale);
            const cv::v_float32 f3 = cv::v_mul(cv::v_cvt_f32(cv::v_reinterpret_as_s32(u3)), v_scale);

            cv::v_store(dst0 + x, f0);
            cv::v_store(dst0 + x + f_lanes, f1);
            cv::v_store(dst0 + x + 2 * f_lanes, f2);
            cv::v_store(dst0 + x + 3 * f_lanes, f3);

            cv::v_store(dst1 + x, f0);
            cv::v_store(dst1 + x + f_lanes, f1);
            cv::v_store(dst1 + x + 2 * f_lanes, f2);
            cv::v_store(dst1 + x + 3 * f_lanes, f3);

            cv::v_store(dst2 + x, f0);
            cv::v_store(dst2 + x + f_lanes, f1);
            cv::v_store(dst2 + x + 2 * f_lanes, f2);
            cv::v_store(dst2 + x + 3 * f_lanes, f3);
        }

        for (; x < pixel_count; ++x) {
            const float val = static_cast<float>(src_row[x]) * kInv255;
            dst0[x] = val;
            dst1[x] = val;
            dst2[x] = val;
        }
    } else {
        cv::Mat src_mat(1, static_cast<int>(pixel_count), CV_8UC1, const_cast<std::uint8_t*>(src_row));
        cv::Mat dst0_mat(1, static_cast<int>(pixel_count), CV_16F, dst0);
        src_mat.convertTo(dst0_mat, CV_16F, 1.0 / 255.0);
        std::copy_n(dst0, pixel_count, dst1);
        std::copy_n(dst0, pixel_count, dst2);
    }
}

template <bool SwapRB>
void pack_3ch_row_f16(
        const std::uint8_t* src_row,
        std::size_t pixel_count,
        Ort::Float16_t* dst0,
        Ort::Float16_t* dst1,
        Ort::Float16_t* dst2
)
{
    // L1-resident tiled SIMD deinterleave (3 x 4 KiB = 12 KiB) + OpenCV F16C/NEON convertTo.
    constexpr std::size_t kTilePixels = 4096;
    alignas(32) std::uint8_t tile0[kTilePixels];
    alignas(32) std::uint8_t tile1[kTilePixels];
    alignas(32) std::uint8_t tile2[kTilePixels];
    const std::size_t u8_lanes = static_cast<std::size_t>(cv::VTraits<cv::v_uint8>::vlanes());

    std::size_t base = 0;
    while (base < pixel_count) {
        const std::size_t chunk = (std::min)(kTilePixels, pixel_count - base);
        const std::uint8_t* src_chunk = src_row + base * 3;
        std::size_t x = 0;
        for (; x + u8_lanes <= chunk; x += u8_lanes) {
            cv::v_uint8 v0;
            cv::v_uint8 v1;
            cv::v_uint8 v2;
            cv::v_load_deinterleave(src_chunk + x * 3, v0, v1, v2);
            if constexpr (SwapRB) {
                cv::v_store(tile0 + x, v2);
                cv::v_store(tile1 + x, v1);
                cv::v_store(tile2 + x, v0);
            } else {
                cv::v_store(tile0 + x, v0);
                cv::v_store(tile1 + x, v1);
                cv::v_store(tile2 + x, v2);
            }
        }
        for (; x < chunk; ++x) {
            const std::size_t off = x * 3;
            if constexpr (SwapRB) {
                tile0[x] = src_chunk[off + 2];
                tile1[x] = src_chunk[off + 1];
                tile2[x] = src_chunk[off + 0];
            } else {
                tile0[x] = src_chunk[off + 0];
                tile1[x] = src_chunk[off + 1];
                tile2[x] = src_chunk[off + 2];
            }
        }

        const int chunk_i = static_cast<int>(chunk);
        cv::Mat(1, chunk_i, CV_8UC1, tile0).convertTo(
                cv::Mat(1, chunk_i, CV_16F, dst0 + base), CV_16F, 1.0 / 255.0
        );
        cv::Mat(1, chunk_i, CV_8UC1, tile1).convertTo(
                cv::Mat(1, chunk_i, CV_16F, dst1 + base), CV_16F, 1.0 / 255.0
        );
        cv::Mat(1, chunk_i, CV_8UC1, tile2).convertTo(
                cv::Mat(1, chunk_i, CV_16F, dst2 + base), CV_16F, 1.0 / 255.0
        );
        base += chunk;
    }
}

template <typename Scalar>
void pack_rgb_planes(const cv::Mat& rgb, std::vector<Scalar>& blob)
{
    if (rgb.empty() || rgb.type() != CV_8UC3) {
        throw ValueError("YOLO input must be a non-empty RGB image.");
    }
    constexpr int depth = std::is_same_v<Scalar, float> ? CV_32F : CV_16F;
    static_assert(sizeof(Scalar) == CV_ELEM_SIZE1(depth));

    const std::size_t plane_size = rgb.total();
    blob.resize(3 * plane_size);
    Scalar* dst0 = blob.data();
    Scalar* dst1 = dst0 + plane_size;
    Scalar* dst2 = dst1 + plane_size;

    if (rgb.isContinuous()) {
        if constexpr (std::is_same_v<Scalar, float>) {
            pack_3ch_row_f32<false>(rgb.ptr<std::uint8_t>(0), plane_size, dst0, dst1, dst2);
        } else {
            pack_3ch_row_f16<false>(rgb.ptr<std::uint8_t>(0), plane_size, dst0, dst1, dst2);
        }
        cv::vx_cleanup();
        return;
    }

    const std::size_t cols = static_cast<std::size_t>(rgb.cols);
    for (int y = 0; y < rgb.rows; ++y) {
        const std::size_t row_off = static_cast<std::size_t>(y) * cols;
        if constexpr (std::is_same_v<Scalar, float>) {
            pack_3ch_row_f32<false>(
                    rgb.ptr<std::uint8_t>(y), cols, dst0 + row_off, dst1 + row_off, dst2 + row_off
            );
        } else {
            pack_3ch_row_f16<false>(
                    rgb.ptr<std::uint8_t>(y), cols, dst0 + row_off, dst1 + row_off, dst2 + row_off
            );
        }
    }
    cv::vx_cleanup();
}

template <typename Scalar>
void pack_letterbox_to_blob(
        const cv::Mat& resized,
        int target_height,
        int target_width,
        std::vector<Scalar>& blob
)
{
    const std::size_t plane_size =
            static_cast<std::size_t>(target_height) * static_cast<std::size_t>(target_width);
    blob.resize(3 * plane_size);
    Scalar* dst0 = blob.data();
    Scalar* dst1 = dst0 + plane_size;
    Scalar* dst2 = dst1 + plane_size;
    const Scalar zero_val{};

    const std::size_t cols = static_cast<std::size_t>(resized.cols);
    const std::size_t stride = static_cast<std::size_t>(target_width);
    const std::size_t right_pad = stride - cols;
    const bool is_bgr = (resized.channels() == 3);

    for (int y = 0; y < resized.rows; ++y) {
        const std::size_t row_off = static_cast<std::size_t>(y) * stride;
        const auto* src_row = resized.ptr<std::uint8_t>(y);
        if constexpr (std::is_same_v<Scalar, float>) {
            if (is_bgr) {
                pack_3ch_row_f32<true>(src_row, cols, dst0 + row_off, dst1 + row_off, dst2 + row_off);
            } else {
                pack_1ch_row(src_row, cols, dst0 + row_off, dst1 + row_off, dst2 + row_off);
            }
        } else {
            if (is_bgr) {
                pack_3ch_row_f16<true>(src_row, cols, dst0 + row_off, dst1 + row_off, dst2 + row_off);
            } else {
                pack_1ch_row(src_row, cols, dst0 + row_off, dst1 + row_off, dst2 + row_off);
            }
        }
        if (right_pad > 0) {
            std::fill_n(dst0 + row_off + cols, right_pad, zero_val);
            std::fill_n(dst1 + row_off + cols, right_pad, zero_val);
            std::fill_n(dst2 + row_off + cols, right_pad, zero_val);
        }
    }

    if (resized.rows < target_height) {
        const std::size_t bottom_off = static_cast<std::size_t>(resized.rows) * stride;
        const std::size_t bottom_count =
                static_cast<std::size_t>(target_height - resized.rows) * stride;
        std::fill_n(dst0 + bottom_off, bottom_count, zero_val);
        std::fill_n(dst1 + bottom_off, bottom_count, zero_val);
        std::fill_n(dst2 + bottom_off, bottom_count, zero_val);
    }
    cv::vx_cleanup();
}

template <typename Scalar>
void checked_letterbox_to_blob(
        const cv::Mat& resized,
        int target_height,
        int target_width,
        std::vector<Scalar>& blob
)
{
    if (resized.empty() || (resized.type() != CV_8UC3 && resized.type() != CV_8UC1) ||
        target_height <= 0 || target_width <= 0 ||
        resized.rows > target_height || resized.cols > target_width) {
        throw ValueError("YOLO letterbox input must be a non-empty 8-bit BGR/gray image within the target size.");
    }
    pack_letterbox_to_blob(resized, target_height, target_width, blob);
}

struct YoloThreadScratch {
    cv::Mat resized;
    std::vector<float> fp32_blob;
    std::vector<Ort::Float16_t> fp16_blob;
};

struct YoloDecodeScratch {
    std::vector<float> best_scores;
    std::vector<int> best_ids;
    std::vector<int> cand_classes;
    std::vector<float> cand_scores;
    std::vector<cv::Rect> cand_boxes;
    std::vector<std::size_t> class_counts;
    std::vector<std::size_t> class_offsets;
    std::vector<int> active_classes;
    std::vector<cv::Rect> sorted_boxes;
    std::vector<float> sorted_scores;
    std::vector<cv::Rect> group_boxes;
    std::vector<float> group_scores;
    std::vector<int> kept;
};

YoloThreadScratch& thread_scratch() noexcept
{
    thread_local YoloThreadScratch scratch;
    return scratch;
}

YoloDecodeScratch& decode_scratch() noexcept
{
    thread_local YoloDecodeScratch scratch;
    return scratch;
}

std::vector<std::string> parse_yaml_classes(const std::filesystem::path& yaml_file)
{
    std::ifstream file(yaml_file);
    if (!file.is_open()) {
        throw PathError("Yolo Config File Not Found: " + BAASTextUtil::path_to_utf8(yaml_file));
    }

    std::string line;
    std::vector<std::string> lines;
    while (std::getline(file, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        lines.push_back(line);
    }

    std::size_t start = 0;
    std::size_t end = 0;
    for (std::size_t i = 0; i < lines.size(); ++i) {
        if (lines[i].find("names:") != std::string::npos) {
            start = i + 1;
        } else if (start > 0 && lines[i].find(':') == std::string::npos) {
            end = i;
            break;
        }
        if (i == lines.size() - 1) {
            end = lines.size();
        }
    }

    std::vector<std::string> names;
    for (std::size_t i = start; i < end; ++i) {
        std::stringstream ss(lines[i]);
        std::string name;
        std::getline(ss, name, ':');
        std::getline(ss, name);
        if (!name.empty() && name.front() == ' ') {
            name.erase(0, 1);
        }
        if (!name.empty()) {
            names.push_back(name);
        }
    }
    return names;
}

} // namespace

void fill_yolo_blob(const cv::Mat& rgb, std::vector<float>& blob)
{
    pack_rgb_planes(rgb, blob);
}

void fill_yolo_blob(const cv::Mat& rgb, std::vector<Ort::Float16_t>& blob)
{
    pack_rgb_planes(rgb, blob);
}

void fill_yolo_letterbox_blob(
        const cv::Mat& resized,
        int target_height,
        int target_width,
        std::vector<float>& blob
)
{
    checked_letterbox_to_blob(resized, target_height, target_width, blob);
}

void fill_yolo_letterbox_blob(
        const cv::Mat& resized,
        int target_height,
        int target_width,
        std::vector<Ort::Float16_t>& blob
)
{
    checked_letterbox_to_blob(resized, target_height, target_width, blob);
}

float BAAS_Yolo_v8::preprocess_input_image_with_scale(
        const cv::Mat& In,
        cv::Mat& Out
) const
{
    if (In.empty() || (In.type() != CV_8UC3 && In.type() != CV_8UC1)) {
        throw ValueError("YOLO expects an 8-bit BGR or grayscale image.");
    }
    const auto [height, width] = img_size;
    if (height <= 0 || width <= 0) {
        throw ValueError("Invalid YOLO image size.");
    }
    const float x_scale = static_cast<float>(In.cols) / static_cast<float>(width);
    const float y_scale = static_cast<float>(In.rows) / static_cast<float>(height);
    const float scale = (std::max)(x_scale, y_scale);
    const int cols = x_scale >= y_scale
            ? width
            : std::clamp(static_cast<int>(static_cast<float>(In.cols) / scale), 1, width);
    const int rows = y_scale >= x_scale
            ? height
            : std::clamp(static_cast<int>(static_cast<float>(In.rows) / scale), 1, height);

    auto& scratch = thread_scratch();
    const cv::Mat* resized_ptr = &In;
    if (In.cols != cols || In.rows != rows) {
        cv::resize(In, scratch.resized, cv::Size(cols, rows));
        resized_ptr = &scratch.resized;
    }

    const bool can_reuse_out =
            Out.rows == height && Out.cols == width && Out.type() == CV_8UC3 &&
            Out.isContinuous() && Out.data != In.data &&
            Out.u != nullptr && Out.u->refcount == 1;
    cv::Mat canvas = can_reuse_out ? Out : cv::Mat(height, width, CV_8UC3);
    cv::Mat region = canvas(cv::Rect(0, 0, cols, rows));
    cv::cvtColor(*resized_ptr, region, In.channels() == 3 ? cv::COLOR_BGR2RGB : cv::COLOR_GRAY2RGB);
    // Zero-fill only the actual letterbox padding border strips.
    if (rows < height) {
        canvas(cv::Rect(0, rows, width, height - rows)).setTo(cv::Scalar::all(0));
    }
    if (cols < width) {
        canvas(cv::Rect(cols, 0, width - cols, rows)).setTo(cv::Scalar::all(0));
    }
    Out = std::move(canvas);
    return scale;
}

void BAAS_Yolo_v8::preprocess_input_image(
        const cv::Mat& In,
        cv::Mat& Out
) const
{
    (void)preprocess_input_image_with_scale(In, Out);
}

void BAAS_Yolo_v8::init_model(const yolo_d& d)
{
    init_model(d, std::vector<std::string>{});
}

void BAAS_Yolo_v8::init_model(
        const yolo_d& d,
        const std::vector<std::string>& model_classes
)
{
    try {
        if (d.modelType != YOLO_DETECT_V8 && d.modelType != YOLO_DETECT_V8_HALF) {
            throw ValueError("Unsupported YOLO model type.");
        }
        if (d.modelType == YOLO_DETECT_V8_HALF) {
            if (d.gpu_id < 0) {
                BAAS_LOG_ERROR(kLog, "yolo.fp16_requires_gpu", "gpu_id", d.gpu_id);
                throw RuntimeError("Fp16 model must use GPU Infer");
            }
#ifndef __CUDA__
            BAAS_LOG_ERROR(kLog, "yolo.fp16_requires_cuda");
            throw RuntimeError("FP16 YOLO model requires a CUDA-enabled build.");
#endif
        }

        if (d.img_size.first <= 0 || d.img_size.second <= 0) {
            throw ValueError("Invalid YOLO image size.");
        }
        const std::uint64_t pixel_count =
                static_cast<std::uint64_t>(d.img_size.first) * static_cast<std::uint64_t>(d.img_size.second);
        if (pixel_count > (std::numeric_limits<std::size_t>::max)() / 3ULL) {
            throw ValueError("YOLO image size overflows tensor buffer.");
        }
        if (!std::isfinite(d.rect_threshold) || d.rect_threshold < 0.0f || d.rect_threshold > 1.0f ||
            !std::isfinite(d.iou_threshold) || d.iou_threshold < 0.0f || d.iou_threshold > 1.0f) {
            throw ValueError("YOLO thresholds must be finite values in [0, 1].");
        }

        std::vector<std::string> candidate_classes =
                !model_classes.empty() ? model_classes : parse_yaml_classes(d.yaml_path);
        if (candidate_classes.empty()) {
            throw ValueError("YOLO model classes must not be empty.");
        }

        OrtRunConfig ort_cfg;
        ort_cfg.gpu_id = d.gpu_id;
        ort_cfg.num_thread = (std::max)(1, d.num_thread);
        ort_cfg.enable_cpu_memory_arena = d.enable_cpu_memory_arena;
        ort_cfg.component_tag = "YOLO";

        OrtSessionRunner candidate_runner;
        candidate_runner.load_session(d.model_path, ort_cfg);

        if (d.modelType == YOLO_DETECT_V8_HALF && candidate_runner.degraded_to_cpu()) {
            throw RuntimeError("Fp16 model must use GPU Infer (CUDA unavailable).");
        }
        if (candidate_runner.input_count() != 1 || candidate_runner.output_count() < 1) {
            throw RuntimeError("YOLO ONNX model must expose exactly one input and at least one output.");
        }
        const auto expected_elem_type = d.modelType == YOLO_DETECT_V8_HALF
                ? ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT16
                : ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT;
        const auto actual_elem_type = candidate_runner.input_element_type(0);
        if (actual_elem_type != expected_elem_type) {
            throw RuntimeError("YOLO ONNX model input tensor element type does not match configured modelType.");
        }
        const auto model_in_shape = candidate_runner.input_shape(0);
        if (model_in_shape.size() != 4) {
            throw RuntimeError("YOLO ONNX model input tensor must have rank 4 [N, C, H, W].");
        }
        if (model_in_shape[0] > 0 && model_in_shape[0] != 1) {
            throw RuntimeError("YOLO ONNX model input batch dimension must be 1.");
        }
        if (model_in_shape[1] > 0 && model_in_shape[1] != 3) {
            throw RuntimeError("YOLO ONNX model input channel dimension must be 3.");
        }
        if ((model_in_shape[2] > 0 && model_in_shape[2] != d.img_size.first) ||
            (model_in_shape[3] > 0 && model_in_shape[3] != d.img_size.second)) {
            throw RuntimeError("YOLO ONNX model input dimensions do not match configured img_size.");
        }
        const auto model_out_shape = candidate_runner.output_shape(0);
        if (model_out_shape.size() == 3 && model_out_shape[1] > 0) {
            if (model_out_shape[1] <= 4 ||
                static_cast<std::size_t>(model_out_shape[1] - 4) != candidate_classes.size()) {
                throw RuntimeError("YOLO ONNX model class count does not match configured classes.");
            }
        }

        // Atomic commit: preserve prior state intact if any validation or load step fails.
        runner_ = std::move(candidate_runner);
        classes = std::move(candidate_classes);
        model_path = d.model_path;
        yaml_path = d.yaml_path;
        type = d.modelType;
        img_size = d.img_size;
        inputNodeDims = {1, 3, d.img_size.first, d.img_size.second};
        tensor_size = 3ULL * static_cast<std::size_t>(pixel_count);
        rect_confidence_threshold = d.rect_threshold;
        iou_threshold = d.iou_threshold;
    } catch (const BAASException& e) {
        BAAS_LOG_ERROR(kLog, "yolo.init_failed", "error", e.what());
        throw RuntimeError(std::string("Failed to Init YOLO Model: ") + e.what());
    } catch (const std::exception& e) {
        BAAS_LOG_ERROR(kLog, "yolo.init_failed", "error", e.what());
        throw RuntimeError(std::string("Failed to Init YOLO Model: ") + e.what());
    }
}

void BAAS_Yolo_v8::run_session(
        const cv::Mat& In,
        yolo_res& Out,
        NMS_option nms_op
) const
{
    if (!runner_.is_loaded()) {
        throw RuntimeError("BAAS_Yolo_v8::run_session called before init_model.");
    }
    if (In.empty() || (In.type() != CV_8UC3 && In.type() != CV_8UC1)) {
        throw ValueError("YOLO expects an 8-bit BGR or grayscale image.");
    }
    const auto [height, width] = img_size;
    if (height <= 0 || width <= 0) {
        throw ValueError("Invalid YOLO image size.");
    }

    Out.results.clear();
    Out.time_info.pre_t = current_time_ms();

    const float x_scale = static_cast<float>(In.cols) / static_cast<float>(width);
    const float y_scale = static_cast<float>(In.rows) / static_cast<float>(height);
    const float resize_scale = (std::max)(x_scale, y_scale);
    const int cols = x_scale >= y_scale
            ? width
            : std::clamp(static_cast<int>(static_cast<float>(In.cols) / resize_scale), 1, width);
    const int rows = y_scale >= x_scale
            ? height
            : std::clamp(static_cast<int>(static_cast<float>(In.rows) / resize_scale), 1, height);

    auto& scratch = thread_scratch();
    const cv::Mat* resized_ptr = &In;
    if (In.cols != cols || In.rows != rows) {
        cv::resize(In, scratch.resized, cv::Size(cols, rows));
        resized_ptr = &scratch.resized;
    }

    switch (type) {
        case YOLO_DETECT_V8: {
            pack_letterbox_to_blob(*resized_ptr, height, width, scratch.fp32_blob);
            _tensor_process(scratch.fp32_blob, resize_scale, Out, nms_op);
            break;
        }
        case YOLO_DETECT_V8_HALF: {
#ifdef __CUDA__
            pack_letterbox_to_blob(*resized_ptr, height, width, scratch.fp16_blob);
            _tensor_process(scratch.fp16_blob, resize_scale, Out, nms_op);
            break;
#else
            throw RuntimeError("FP16 YOLO model requires a CUDA-enabled build.");
#endif
        }
    }
}

void BAAS_Yolo_v8::warm_up() const
{
    if (!runner_.is_loaded()) {
        throw RuntimeError("BAAS_Yolo_v8::warm_up called before init_model.");
    }
    auto& scratch = thread_scratch();
    switch (type) {
        case YOLO_DETECT_V8: {
            scratch.fp32_blob.assign(tensor_size, 0.0f);
            Ort::Value input_tensor = Ort::Value::CreateTensor<float>(
                    memory_info_,
                    scratch.fp32_blob.data(),
                    scratch.fp32_blob.size(),
                    inputNodeDims.data(),
                    inputNodeDims.size()
            );
            (void)runner_.run(&input_tensor, 1);
            break;
        }
        case YOLO_DETECT_V8_HALF: {
#ifdef __CUDA__
            scratch.fp16_blob.assign(tensor_size, Ort::Float16_t{});
            Ort::Value input_tensor = Ort::Value::CreateTensor<Ort::Float16_t>(
                    memory_info_,
                    scratch.fp16_blob.data(),
                    scratch.fp16_blob.size(),
                    inputNodeDims.data(),
                    inputNodeDims.size()
            );
            (void)runner_.run(&input_tensor, 1);
            break;
#else
            throw RuntimeError("FP16 YOLO model requires a CUDA-enabled build.");
#endif
        }
    }
}

template <typename Scalar>
void BAAS_Yolo_v8::_tensor_process(
        std::vector<Scalar>& blob,
        float resize_scale,
        yolo_res& Out,
        NMS_option nms_op
) const
{
    if (blob.size() != tensor_size) {
        throw RuntimeError("YOLO input tensor size mismatch.");
    }
    Ort::Value inputTensor = Ort::Value::CreateTensor<Scalar>(
            memory_info_,
            blob.data(),
            blob.size(),
            inputNodeDims.data(),
            inputNodeDims.size()
    );
    Out.time_info.infer_t = current_time_ms();

    auto outputTensor = runner_.run(&inputTensor, 1);
    Out.time_info.post_t = current_time_ms();

    if (outputTensor.empty() || !outputTensor.front().IsTensor()) {
        throw RuntimeError("Unexpected YOLO output tensor.");
    }
    const auto info = outputTensor.front().GetTensorTypeAndShapeInfo();
    const auto dims = info.GetShape();
    constexpr auto max_dim = (std::numeric_limits<int>::max)();
    const auto element_type = info.GetElementType();
    if (dims.size() != 3 || dims[0] != 1 || dims[1] <= 4 || dims[1] > max_dim ||
        dims[2] <= 0 || dims[2] > max_dim ||
        static_cast<std::size_t>(dims[1] - 4) != classes.size() ||
        (element_type != ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT &&
         element_type != ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT16)) {
        throw RuntimeError("Unexpected YOLO output tensor.");
    }
    const cv::Mat rows(
            static_cast<int>(dims[1]),
            static_cast<int>(dims[2]),
            element_type == ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT ? CV_32F : CV_16F,
            outputTensor.front().GetTensorMutableRawData()
    );
    decode_yolo_output(
            rows, classes.size(), resize_scale, rect_confidence_threshold, iou_threshold, nms_op, Out.results
    );

    const double t_end = current_time_ms();
    Out.time_info.pre_t = Out.time_info.infer_t - Out.time_info.pre_t;
    Out.time_info.infer_t = Out.time_info.post_t - Out.time_info.infer_t;
    Out.time_info.post_t = t_end - Out.time_info.post_t;
}

void decode_yolo_output(
        const cv::Mat& output,
        std::size_t class_count,
        float scale,
        float confidence_threshold,
        float iou_threshold,
        NMS_option mode,
        std::vector<yolo_single_res>& results
)
{
    if (output.empty() || output.rows <= 4 || class_count == 0 ||
        class_count != static_cast<std::size_t>(output.rows - 4) ||
        (output.type() != CV_32F && output.type() != CV_16F)) {
        throw ValueError("YOLO output must have one row per coordinate and class.");
    }
    if (!std::isfinite(scale) || scale <= 0.0f) {
        throw ValueError("YOLO decode scale must be a finite positive number.");
    }
    if (!std::isfinite(confidence_threshold) || confidence_threshold < 0.0f ||
        !std::isfinite(iou_threshold) || iou_threshold < 0.0f) {
        throw ValueError("YOLO decode thresholds must be finite non-negative numbers.");
    }
    if (mode != GROUP_NMS && mode != WHOLE_NMS && mode != NO_NMS) {
        throw ValueError("Unsupported YOLO NMS option.");
    }

    results.clear();
    cv::Mat rows = output;
    if (rows.type() == CV_16F) {
        output.convertTo(rows, CV_32F);
    }

    auto& scratch = decode_scratch();
    const int cols = rows.cols;
    const std::size_t col_count = static_cast<std::size_t>(cols);
    scratch.best_scores.assign(col_count, confidence_threshold);
    scratch.best_ids.assign(col_count, -1);

    // Scan contiguous class rows via portable SIMD. Strict comparison preserves
    // the first class on ties while excluding non-finite (+Inf / NaN) scores.
    float* best_scores = scratch.best_scores.data();
    int* best_ids = scratch.best_ids.data();
    const float pos_inf = std::numeric_limits<float>::infinity();
    const cv::v_float32 v_pos_inf = cv::vx_setall_f32(pos_inf);
    const int f_lanes = cv::VTraits<cv::v_float32>::vlanes();

    for (int row = 4; row < rows.rows; ++row) {
        const int cls_id = row - 4;
        const float* values = rows.ptr<float>(row);
        const cv::v_int32 v_cls = cv::vx_setall_s32(cls_id);
        int i = 0;
        for (; i + f_lanes <= cols; i += f_lanes) {
            const cv::v_float32 v_val = cv::vx_load(values + i);
            const cv::v_float32 v_cur = cv::vx_load(best_scores + i);
            const cv::v_float32 v_mask = cv::v_and(cv::v_gt(v_val, v_cur), cv::v_lt(v_val, v_pos_inf));
            if (cv::v_check_any(v_mask)) {
                cv::v_store(best_scores + i, cv::v_select(v_mask, v_val, v_cur));
                cv::v_store(
                        best_ids + i,
                        cv::v_select(cv::v_reinterpret_as_s32(v_mask), v_cls, cv::vx_load(best_ids + i))
                );
            }
        }
        for (; i < cols; ++i) {
            const float val = values[i];
            if (val > best_scores[i] && val < pos_inf) {
                best_scores[i] = val;
                best_ids[i] = cls_id;
            }
        }
    }
    cv::vx_cleanup();

    const int* ids = best_ids;
    const float* best = best_scores;
    const auto* xs = rows.ptr<float>(0);
    const auto* ys = rows.ptr<float>(1);
    const auto* widths = rows.ptr<float>(2);
    const auto* heights = rows.ptr<float>(3);
    // Keep coordinates and derived x+w / y+h well inside signed int32_t bounds (2^28 = INT_MAX/8 + 0.125).
    constexpr float kMaxCoord = 268435456.0f;

    scratch.cand_classes.clear();
    scratch.cand_scores.clear();
    scratch.cand_boxes.clear();
    scratch.active_classes.clear();
    if (mode == GROUP_NMS) {
        // Re-zero on every call: a prior exception may have left stale per-class counts behind.
        scratch.class_counts.assign(class_count, 0);
        scratch.class_offsets.resize(class_count, 0);
    }

    for (int i = 0; i < cols; ++i) {
        const int id = ids[i];
        if (id < 0 || !std::isfinite(best[i])) {
            continue;
        }
        if (!std::isfinite(xs[i]) || !std::isfinite(ys[i]) ||
            !std::isfinite(widths[i]) || !std::isfinite(heights[i]) ||
            widths[i] <= 0.0f || heights[i] <= 0.0f) {
            continue;
        }
        const float left_f = (xs[i] - 0.5f * widths[i]) * scale;
        const float top_f = (ys[i] - 0.5f * heights[i]) * scale;
        const float width_f = widths[i] * scale;
        const float height_f = heights[i] * scale;
        if (!std::isfinite(left_f) || !std::isfinite(top_f) ||
            !std::isfinite(width_f) || !std::isfinite(height_f) ||
            std::abs(left_f) > kMaxCoord || std::abs(top_f) > kMaxCoord ||
            width_f <= 0.0f || width_f > kMaxCoord ||
            height_f <= 0.0f || height_f > kMaxCoord) {
            continue;
        }
        const int box_w = static_cast<int>(width_f);
        const int box_h = static_cast<int>(height_f);
        if (box_w <= 0 || box_h <= 0) {
            continue;
        }
        const cv::Rect box(
                static_cast<int>(left_f),
                static_cast<int>(top_f),
                box_w,
                box_h
        );
        if (mode == NO_NMS) {
            results.push_back({id, best[i], box});
            continue;
        }
        scratch.cand_classes.push_back(id);
        scratch.cand_scores.push_back(best[i]);
        scratch.cand_boxes.push_back(box);
        if (mode == GROUP_NMS) {
            const auto cls_idx = static_cast<std::size_t>(id);
            if (scratch.class_counts[cls_idx] == 0) {
                scratch.active_classes.push_back(id);
            }
            ++scratch.class_counts[cls_idx];
        }
    }

    if (mode == NO_NMS || scratch.cand_boxes.empty()) {
        return;
    }

    if (mode == WHOLE_NMS) {
        BAASImageUtil::nms_boxes(
                scratch.cand_boxes,
                scratch.cand_scores,
                confidence_threshold,
                iou_threshold,
                scratch.kept
        );
        results.reserve(scratch.kept.size());
        for (const int index : scratch.kept) {
            const auto pos = static_cast<std::size_t>(index);
            results.push_back({scratch.cand_classes[pos], scratch.cand_scores[pos], scratch.cand_boxes[pos]});
        }
        return;
    }

    // GROUP_NMS: preserve exact ascending class_id order and within-class proposal order.
    std::sort(scratch.active_classes.begin(), scratch.active_classes.end());
    if (scratch.active_classes.size() == 1) {
        const int cls = scratch.active_classes[0];
        scratch.class_counts[static_cast<std::size_t>(cls)] = 0;
        BAASImageUtil::nms_boxes(
                scratch.cand_boxes,
                scratch.cand_scores,
                confidence_threshold,
                iou_threshold,
                scratch.kept
        );
        results.reserve(scratch.kept.size());
        for (const int index : scratch.kept) {
            const auto pos = static_cast<std::size_t>(index);
            results.push_back({cls, scratch.cand_scores[pos], scratch.cand_boxes[pos]});
        }
        return;
    }

    const std::size_t total_cands = scratch.cand_boxes.size();
    scratch.sorted_boxes.resize(total_cands);
    scratch.sorted_scores.resize(total_cands);

    struct ClassSlice {
        int cls;
        std::size_t start;
        std::size_t count;
    };
    std::vector<ClassSlice> slices;
    slices.reserve(scratch.active_classes.size());
    std::size_t running_offset = 0;
    for (const int cls : scratch.active_classes) {
        const auto cls_idx = static_cast<std::size_t>(cls);
        const std::size_t count = scratch.class_counts[cls_idx];
        scratch.class_offsets[cls_idx] = running_offset;
        scratch.class_counts[cls_idx] = 0;
        slices.push_back(ClassSlice{cls, running_offset, count});
        running_offset += count;
    }

    for (std::size_t k = 0; k < total_cands; ++k) {
        const auto cls_idx = static_cast<std::size_t>(scratch.cand_classes[k]);
        const std::size_t dst_pos = scratch.class_offsets[cls_idx]++;
        scratch.sorted_boxes[dst_pos] = scratch.cand_boxes[k];
        scratch.sorted_scores[dst_pos] = scratch.cand_scores[k];
    }

    for (const auto& slice : slices) {
        scratch.group_boxes.assign(
                scratch.sorted_boxes.begin() + static_cast<std::ptrdiff_t>(slice.start),
                scratch.sorted_boxes.begin() + static_cast<std::ptrdiff_t>(slice.start + slice.count)
        );
        scratch.group_scores.assign(
                scratch.sorted_scores.begin() + static_cast<std::ptrdiff_t>(slice.start),
                scratch.sorted_scores.begin() + static_cast<std::ptrdiff_t>(slice.start + slice.count)
        );
        BAASImageUtil::nms_boxes(
                scratch.group_boxes,
                scratch.group_scores,
                confidence_threshold,
                iou_threshold,
                scratch.kept
        );
        for (const int index : scratch.kept) {
            const auto pos = static_cast<std::size_t>(index);
            results.push_back({slice.cls, scratch.group_scores[pos], scratch.group_boxes[pos]});
        }
    }
}

BAAS_NAMESPACE_END
