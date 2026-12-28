// normalize_ocr_input must keep multiply and subtract as two separately rounded FP32 operations
// (bit-exact with f77e92a); disable FMA contraction before any header, including OpenCV intrinsics.
#if defined(_MSC_VER) && !defined(__clang__)
#pragma fp_contract(off)
#elif defined(__clang__)
#pragma STDC FP_CONTRACT OFF
#endif

#include "ocr/OcrUtils.h"

#include <algorithm>
#include <array>
#include <cassert>
#include <cmath>
#include <cstddef>
#include <cstdint>

#include <opencv2/core/hal/intrin.hpp>
#include <opencv2/imgproc.hpp>

#include "BAASExceptions.h"
#include "ocr/clipper.h"

BAAS_NAMESPACE_BEGIN

void from_json(
        const nlohmann::json& j,
        cv::Point& point
)
{
    point.x = j.at(0).get<int>();
    point.y = j.at(1).get<int>();
}

void to_json(
        nlohmann::json& j,
        const cv::Point& p
)
{
    j = nlohmann::json::array({p.x, p.y});
}

void to_json(
        nlohmann::json& j,
        const TextBox& box
)
{
    assert(box.boxPoint.size() == 4);

    j = nlohmann::json::array();
    nlohmann::json temp;
    to_json(temp, box.boxPoint[0]);
    j.push_back(temp);
    to_json(temp, box.boxPoint[1]);
    j.push_back(temp);
    to_json(temp, box.boxPoint[2]);
    j.push_back(temp);
    to_json(temp, box.boxPoint[3]);
    j.push_back(temp);
    j.push_back(box.score);
}

void from_json(
        const nlohmann::json& j,
        TextBox& box
)
{
    assert(j.is_array());
    assert(j.size() == 5);
    box.boxPoint.resize(4);
    from_json(j.at(0), box.boxPoint[0]);
    from_json(j.at(1), box.boxPoint[1]);
    from_json(j.at(2), box.boxPoint[2]);
    from_json(j.at(3), box.boxPoint[3]);
    box.score = j.at(4).get<float>();
}

double getCurrentTime()
{
    return (static_cast<double>(cv::getTickCount())) / cv::getTickFrequency() * 1000.0;
}

ScaleParam getScaleParam(
        const cv::Mat& src,
        const int targetSize
)
{
    const int srcWidth = src.cols;
    const int srcHeight = src.rows;
    int dstWidth = srcWidth;
    int dstHeight = srcHeight;

    const float ratio = srcWidth > srcHeight
            ? static_cast<float>(targetSize) / static_cast<float>(srcWidth)
            : static_cast<float>(targetSize) / static_cast<float>(srcHeight);
    dstWidth = static_cast<int>(static_cast<float>(srcWidth) * ratio);
    dstHeight = static_cast<int>(static_cast<float>(srcHeight) * ratio);
    if (dstWidth % 32 != 0) {
        dstWidth = (dstWidth / 32) * 32;
        dstWidth = (std::max)(dstWidth, 32);
    }
    if (dstHeight % 32 != 0) {
        dstHeight = (dstHeight / 32) * 32;
        dstHeight = (std::max)(dstHeight, 32);
    }
    const float ratioWidth = static_cast<float>(dstWidth) / static_cast<float>(srcWidth);
    const float ratioHeight = static_cast<float>(dstHeight) / static_cast<float>(srcHeight);
    return {srcWidth, srcHeight, dstWidth, dstHeight, ratioWidth, ratioHeight};
}

std::vector<cv::Point2f> getBox(const cv::RotatedRect& rect)
{
    cv::Point2f vertices[4];
    rect.points(vertices);
    return std::vector<cv::Point2f>(vertices, vertices + 4);
}

cv::Mat getRotateCropImage(
        const cv::Mat& src,
        std::vector<cv::Point> box
)
{
    if (src.empty() || box.size() < 4) {
        throw ValueError("getRotateCropImage requires a non-empty image and 4 box points.");
    }

    const std::array<int, 4> collectX = {box[0].x, box[1].x, box[2].x, box[3].x};
    const std::array<int, 4> collectY = {box[0].y, box[1].y, box[2].y, box[3].y};
    const int raw_left = *std::min_element(collectX.begin(), collectX.end());
    const int raw_right = *std::max_element(collectX.begin(), collectX.end());
    const int raw_top = *std::min_element(collectY.begin(), collectY.end());
    const int raw_bottom = *std::max_element(collectY.begin(), collectY.end());

    // Clamp the bounding box to a valid non-empty ROI view (zero-copy submatrix).
    const int roi_left = std::clamp(raw_left, 0, src.cols - 1);
    const int roi_top = std::clamp(raw_top, 0, src.rows - 1);
    const int roi_right = std::clamp(raw_right, roi_left + 1, src.cols);
    const int roi_bottom = std::clamp(raw_bottom, roi_top + 1, src.rows);
    const cv::Mat roi_view = src(cv::Rect(roi_left, roi_top, roi_right - roi_left, roi_bottom - roi_top));

    const double dx_w = static_cast<double>(box[0].x) - static_cast<double>(box[1].x);
    const double dy_w = static_cast<double>(box[0].y) - static_cast<double>(box[1].y);
    const double dx_h = static_cast<double>(box[0].x) - static_cast<double>(box[3].x);
    const double dy_h = static_cast<double>(box[0].y) - static_cast<double>(box[3].y);
    // Cap output edges before the int cast: blocks multi-GB allocations and double->int overflow UB.
    const auto crop_edge = [](double len) noexcept {
        constexpr double kMaxCropEdge = 32768.0;
        return static_cast<int>(std::isfinite(len) ? (std::min)((std::max)(len, 1.0), kMaxCropEdge) : 1.0);
    };
    const int imgCropWidth = crop_edge(std::sqrt(dx_w * dx_w + dy_w * dy_w));
    const int imgCropHeight = crop_edge(std::sqrt(dx_h * dx_h + dy_h * dy_h));

    cv::Mat partImg;
    if (raw_left >= raw_right || raw_top >= raw_bottom) {
        cv::resize(roi_view, partImg, cv::Size(imgCropWidth, imgCropHeight), 0.0, 0.0, cv::INTER_LINEAR);
    } else {
        cv::Point2f ptsDst[4];
        ptsDst[0] = cv::Point2f(0.0f, 0.0f);
        ptsDst[1] = cv::Point2f(static_cast<float>(imgCropWidth), 0.0f);
        ptsDst[2] = cv::Point2f(static_cast<float>(imgCropWidth), static_cast<float>(imgCropHeight));
        ptsDst[3] = cv::Point2f(0.0f, static_cast<float>(imgCropHeight));

        cv::Point2f ptsSrc[4];
        ptsSrc[0] = cv::Point2f(static_cast<float>(box[0].x - roi_left), static_cast<float>(box[0].y - roi_top));
        ptsSrc[1] = cv::Point2f(static_cast<float>(box[1].x - roi_left), static_cast<float>(box[1].y - roi_top));
        ptsSrc[2] = cv::Point2f(static_cast<float>(box[2].x - roi_left), static_cast<float>(box[2].y - roi_top));
        ptsSrc[3] = cv::Point2f(static_cast<float>(box[3].x - roi_left), static_cast<float>(box[3].y - roi_top));

        const cv::Mat M = cv::getPerspectiveTransform(ptsSrc, ptsDst);
        if (!cv::checkRange(M)) {
            cv::resize(roi_view, partImg, cv::Size(imgCropWidth, imgCropHeight), 0.0, 0.0, cv::INTER_LINEAR);
        } else {
            cv::warpPerspective(
                    roi_view,
                    partImg,
                    M,
                    cv::Size(imgCropWidth, imgCropHeight),
                    cv::BORDER_REPLICATE
            );
        }
    }

    if (static_cast<float>(partImg.rows) >= static_cast<float>(partImg.cols) * 1.5f) {
        cv::Mat transposed;
        cv::transpose(partImg, transposed);
        cv::flip(transposed, transposed, 0);
        return transposed;
    }
    return partImg;
}

namespace {

constexpr float kMaxUnClipCoord = 1.0e6f;
constexpr double kMaxUnClipDistance = 1.0e6;

bool cv_point_x_less(
        const cv::Point2f& a,
        const cv::Point2f& b
)
{
    return a.x < b.x;
}

double get_contour_offset_distance(
        const std::vector<cv::Point2f>& box,
        float unClipRatio
)
{
    const std::size_t size = box.size();
    if (size < 3 || !std::isfinite(unClipRatio)) {
        return 0.0;
    }
    double area = 0.0;
    double dist = 0.0;
    for (std::size_t i = 0; i < size; ++i) {
        const std::size_t next = (i + 1) % size;
        const double x1 = static_cast<double>(box[i].x);
        const double y1 = static_cast<double>(box[i].y);
        const double x2 = static_cast<double>(box[next].x);
        const double y2 = static_cast<double>(box[next].y);
        area += x1 * y2 - y1 * x2;
        const double dx = x1 - x2;
        const double dy = y1 - y2;
        dist += std::sqrt(dx * dx + dy * dy);
    }
    area = std::fabs(area * 0.5);
    if (!std::isfinite(area) || !std::isfinite(dist) || dist <= 0.0) {
        return 0.0;
    }
    return (area * static_cast<double>(unClipRatio)) / dist;
}

} // namespace

std::vector<cv::Point2f> getMinBoxes(
        const cv::RotatedRect& boxRect,
        float& maxSideLen
)
{
    maxSideLen = (std::max)(boxRect.size.width, boxRect.size.height);
    std::vector<cv::Point2f> boxPoint = getBox(boxRect);
    std::sort(boxPoint.begin(), boxPoint.end(), cv_point_x_less);
    int index1 = 0;
    int index2 = 2;
    int index3 = 3;
    int index4 = 1;
    if (boxPoint[1].y > boxPoint[0].y) {
        index1 = 0;
        index4 = 1;
    } else {
        index1 = 1;
        index4 = 0;
    }
    if (boxPoint[3].y > boxPoint[2].y) {
        index2 = 2;
        index3 = 3;
    } else {
        index2 = 3;
        index3 = 2;
    }
    std::vector<cv::Point2f> minBox(4);
    minBox[0] = boxPoint[index1];
    minBox[1] = boxPoint[index2];
    minBox[2] = boxPoint[index3];
    minBox[3] = boxPoint[index4];
    return minBox;
}

float boxScoreFast(
        const std::vector<cv::Point2f>& boxes,
        const cv::Mat& pred
)
{
    const int width = pred.cols;
    const int height = pred.rows;

    const std::array<float, 4> arrayX = {boxes[0].x, boxes[1].x, boxes[2].x, boxes[3].x};
    const std::array<float, 4> arrayY = {boxes[0].y, boxes[1].y, boxes[2].y, boxes[3].y};

    const int minX = clamp(static_cast<int>(std::floor(*std::min_element(arrayX.begin(), arrayX.end()))), 0, width - 1);
    const int maxX = clamp(static_cast<int>(std::ceil(*std::max_element(arrayX.begin(), arrayX.end()))), 0, width - 1);
    const int minY = clamp(static_cast<int>(std::floor(*std::min_element(arrayY.begin(), arrayY.end()))), 0, height - 1);
    const int maxY = clamp(static_cast<int>(std::ceil(*std::max_element(arrayY.begin(), arrayY.end()))), 0, height - 1);

    cv::Mat mask = cv::Mat::zeros(maxY - minY + 1, maxX - minX + 1, CV_8UC1);

    cv::Point box[4];
    box[0] = cv::Point(static_cast<int>(boxes[0].x) - minX, static_cast<int>(boxes[0].y) - minY);
    box[1] = cv::Point(static_cast<int>(boxes[1].x) - minX, static_cast<int>(boxes[1].y) - minY);
    box[2] = cv::Point(static_cast<int>(boxes[2].x) - minX, static_cast<int>(boxes[2].y) - minY);
    box[3] = cv::Point(static_cast<int>(boxes[3].x) - minX, static_cast<int>(boxes[3].y) - minY);
    const cv::Point* pts[1] = {box};
    const int npts[] = {4};
    cv::fillPoly(mask, pts, npts, 1, cv::Scalar(1));

    const cv::Mat croppedImg = pred(cv::Rect(minX, minY, maxX - minX + 1, maxY - minY + 1));

    return static_cast<float>(cv::mean(croppedImg, mask)[0]);
}

cv::RotatedRect unClip(
        std::vector<cv::Point2f> box,
        float unClipRatio
)
{
    if (box.size() < 3 || !std::isfinite(unClipRatio)) {
        return cv::RotatedRect{};
    }
    for (const auto& pt : box) {
        if (!std::isfinite(pt.x) || !std::isfinite(pt.y) ||
            std::fabs(pt.x) > kMaxUnClipCoord || std::fabs(pt.y) > kMaxUnClipCoord) {
            return cv::RotatedRect{};
        }
    }

    const double distance = get_contour_offset_distance(box, unClipRatio);
    if (!std::isfinite(distance) || std::fabs(distance) > kMaxUnClipDistance) {
        return cv::RotatedRect{};
    }

    ClipperLib::Paths soln;
    try {
        ClipperLib::ClipperOffset offset;
        ClipperLib::Path p;
        p.reserve(box.size());
        for (const auto& pt : box) {
            p.emplace_back(
                    static_cast<ClipperLib::cInt>(pt.x),
                    static_cast<ClipperLib::cInt>(pt.y)
            );
        }
        offset.AddPath(p, ClipperLib::jtRound, ClipperLib::etClosedPolygon);
        offset.Execute(soln, distance);
    } catch (const ClipperLib::clipperException&) {
        return cv::RotatedRect{};
    }

    std::size_t total_points = 0;
    for (const auto& path : soln) {
        total_points += path.size();
    }
    std::vector<cv::Point2f> points;
    points.reserve(total_points);
    for (const auto& path : soln) {
        for (const auto& pt : path) {
            points.emplace_back(static_cast<float>(pt.X), static_cast<float>(pt.Y));
        }
    }

    if (points.empty()) {
        return cv::RotatedRect{};
    }
    return cv::minAreaRect(points);
}

namespace {

inline void store_normalized_u8_vec(
        const cv::v_uint8& v,
        const cv::v_float32& v_scale,
        const cv::v_float32& v_bias,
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

    // Preserve two separate FP32 roundings (multiply then subtract, no FMA contraction).
    cv::v_store(dst, cv::v_sub(cv::v_mul(cv::v_cvt_f32(cv::v_reinterpret_as_s32(u0)), v_scale), v_bias));
    cv::v_store(
            dst + f_lanes,
            cv::v_sub(cv::v_mul(cv::v_cvt_f32(cv::v_reinterpret_as_s32(u1)), v_scale), v_bias)
    );
    cv::v_store(
            dst + 2 * f_lanes,
            cv::v_sub(cv::v_mul(cv::v_cvt_f32(cv::v_reinterpret_as_s32(u2)), v_scale), v_bias)
    );
    cv::v_store(
            dst + 3 * f_lanes,
            cv::v_sub(cv::v_mul(cv::v_cvt_f32(cv::v_reinterpret_as_s32(u3)), v_scale), v_bias)
    );
}

void normalize_bgr_row_to_chw(
        const std::uint8_t* src_row,
        std::size_t pixel_count,
        const std::array<float, 3>& scale,
        const std::array<float, 3>& bias,
        float* dst0,
        float* dst1,
        float* dst2
) noexcept
{
    const std::size_t u8_lanes = static_cast<std::size_t>(cv::VTraits<cv::v_uint8>::vlanes());
    const int f_lanes = cv::VTraits<cv::v_float32>::vlanes();
    const cv::v_float32 vs0 = cv::vx_setall_f32(scale[0]);
    const cv::v_float32 vs1 = cv::vx_setall_f32(scale[1]);
    const cv::v_float32 vs2 = cv::vx_setall_f32(scale[2]);
    const cv::v_float32 vb0 = cv::vx_setall_f32(bias[0]);
    const cv::v_float32 vb1 = cv::vx_setall_f32(bias[1]);
    const cv::v_float32 vb2 = cv::vx_setall_f32(bias[2]);

    std::size_t x = 0;
    for (; x + u8_lanes <= pixel_count; x += u8_lanes) {
        cv::v_uint8 v0;
        cv::v_uint8 v1;
        cv::v_uint8 v2;
        cv::v_load_deinterleave(src_row + x * 3, v0, v1, v2);
        store_normalized_u8_vec(v0, vs0, vb0, dst0 + x, f_lanes);
        store_normalized_u8_vec(v1, vs1, vb1, dst1 + x, f_lanes);
        store_normalized_u8_vec(v2, vs2, vb2, dst2 + x, f_lanes);
    }

    const float s0 = scale[0];
    const float s1 = scale[1];
    const float s2 = scale[2];
    const float b0 = bias[0];
    const float b1 = bias[1];
    const float b2 = bias[2];
    for (; x < pixel_count; ++x) {
        const std::size_t off = x * 3;
        const float p0 = static_cast<float>(src_row[off + 0]) * s0;
        const float p1 = static_cast<float>(src_row[off + 1]) * s1;
        const float p2 = static_cast<float>(src_row[off + 2]) * s2;
        dst0[x] = p0 - b0;
        dst1[x] = p1 - b1;
        dst2[x] = p2 - b2;
    }
}

} // namespace

void normalize_ocr_input(
        const cv::Mat& src,
        const std::array<float, 3>& mean,
        const std::array<float, 3>& scale,
        std::vector<float>& output
)
{
    if (src.empty() || src.type() != CV_8UC3) {
        throw ValueError("OCR input must be a non-empty BGR image.");
    }

    const std::size_t plane_size = src.total();
    output.resize(plane_size * 3);
    const std::array<float, 3> bias = {
            mean[0] * scale[0],
            mean[1] * scale[1],
            mean[2] * scale[2]
    };

    float* dst0 = output.data();
    float* dst1 = dst0 + plane_size;
    float* dst2 = dst1 + plane_size;

    if (src.isContinuous()) {
        normalize_bgr_row_to_chw(src.ptr<std::uint8_t>(0), plane_size, scale, bias, dst0, dst1, dst2);
    } else {
        const std::size_t cols = static_cast<std::size_t>(src.cols);
        for (int y = 0; y < src.rows; ++y) {
            const std::size_t row_off = static_cast<std::size_t>(y) * cols;
            normalize_bgr_row_to_chw(
                    src.ptr<std::uint8_t>(y),
                    cols,
                    scale,
                    bias,
                    dst0 + row_off,
                    dst1 + row_off,
                    dst2 + row_off
            );
        }
    }
    cv::vx_cleanup();
}

BAAS_NAMESPACE_END
