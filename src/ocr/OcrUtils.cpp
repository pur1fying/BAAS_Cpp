#include "ocr/OcrUtils.h"

#include <algorithm>
#include <array>
#include <cassert>
#include <cmath>
#include <cstddef>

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

    cv::Mat image;
    src.copyTo(image);
    std::vector<cv::Point> points = std::move(box);

    const std::array<int, 4> collectX = {points[0].x, points[1].x, points[2].x, points[3].x};
    const std::array<int, 4> collectY = {points[0].y, points[1].y, points[2].y, points[3].y};
    const int left = *std::min_element(collectX.begin(), collectX.end());
    const int right = *std::max_element(collectX.begin(), collectX.end());
    const int top = *std::min_element(collectY.begin(), collectY.end());
    const int bottom = *std::max_element(collectY.begin(), collectY.end());

    cv::Mat imgCrop;
    image(cv::Rect(left, top, right - left, bottom - top)).copyTo(imgCrop);

    for (auto& point : points) {
        point.x -= left;
        point.y -= top;
    }

    const auto dx_w = static_cast<double>(points[0].x - points[1].x);
    const auto dy_w = static_cast<double>(points[0].y - points[1].y);
    const auto dx_h = static_cast<double>(points[0].x - points[3].x);
    const auto dy_h = static_cast<double>(points[0].y - points[3].y);
    const int imgCropWidth = (std::max)(1, static_cast<int>(std::sqrt(dx_w * dx_w + dy_w * dy_w)));
    const int imgCropHeight = (std::max)(1, static_cast<int>(std::sqrt(dx_h * dx_h + dy_h * dy_h)));

    cv::Point2f ptsDst[4];
    ptsDst[0] = cv::Point2f(0.0f, 0.0f);
    ptsDst[1] = cv::Point2f(static_cast<float>(imgCropWidth), 0.0f);
    ptsDst[2] = cv::Point2f(static_cast<float>(imgCropWidth), static_cast<float>(imgCropHeight));
    ptsDst[3] = cv::Point2f(0.0f, static_cast<float>(imgCropHeight));

    cv::Point2f ptsSrc[4];
    ptsSrc[0] = cv::Point2f(static_cast<float>(points[0].x), static_cast<float>(points[0].y));
    ptsSrc[1] = cv::Point2f(static_cast<float>(points[1].x), static_cast<float>(points[1].y));
    ptsSrc[2] = cv::Point2f(static_cast<float>(points[2].x), static_cast<float>(points[2].y));
    ptsSrc[3] = cv::Point2f(static_cast<float>(points[3].x), static_cast<float>(points[3].y));

    const cv::Mat M = cv::getPerspectiveTransform(ptsSrc, ptsDst);

    cv::Mat partImg;
    cv::warpPerspective(
            imgCrop,
            partImg,
            M,
            cv::Size(imgCropWidth, imgCropHeight),
            cv::BORDER_REPLICATE
    );

    if (static_cast<float>(partImg.rows) >= static_cast<float>(partImg.cols) * 1.5f) {
        cv::Mat srcCopy(partImg.rows, partImg.cols, partImg.depth());
        cv::transpose(partImg, srcCopy);
        cv::flip(srcCopy, srcCopy, 0);
        return srcCopy;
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

    cv::Mat croppedImg;
    pred(cv::Rect(minX, minY, maxX - minX + 1, maxY - minY + 1)).copyTo(croppedImg);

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
    std::array<cv::Mat, 3> planes;
    cv::split(src, planes.data());
    output.resize(src.total() * planes.size());
    for (std::size_t channel = 0; channel < planes.size(); ++channel) {
        cv::Mat dst(src.size(), CV_32F, output.data() + channel * src.total());
        // Preserve the two FP32 roundings. A fused scale/bias can change REC tokens.
        planes[channel].convertTo(dst, CV_32F, scale[channel]);
        cv::subtract(dst, cv::Scalar(mean[channel] * scale[channel]), dst);
    }
}

BAAS_NAMESPACE_END
