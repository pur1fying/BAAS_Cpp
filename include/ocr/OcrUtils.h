#ifndef BAAS_CPP_OCR_OCRUTILS_H_
#define BAAS_CPP_OCR_OCRUTILS_H_

#include <sys/stat.h>

#include <algorithm>
#include <cmath>
#include <memory>
#include <numeric>
#include <string>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>
#include <opencv2/core.hpp>

#include "ocr/OcrStruct.h"

BAAS_NAMESPACE_BEGIN

void to_json(
        nlohmann::json& j,
        const cv::Point& point
);

void from_json(
        const nlohmann::json& j,
        cv::Point& point
);

void to_json(
        nlohmann::json& j,
        const TextBox& box
);

void from_json(
        const nlohmann::json& j,
        TextBox& box
);

template <class T>
inline T clamp(
        T x,
        T min_val,
        T max_val
)
{
    if (x > max_val) {
        return max_val;
    }
    if (x < min_val) {
        return min_val;
    }
    return x;
}

double getCurrentTime();

inline bool isFileExists(const std::string& name)
{
    struct stat buffer{};
    return stat(name.c_str(), &buffer) == 0;
}

ScaleParam getScaleParam(
        cv::Mat& src,
        int targetSize
);

std::vector<cv::Point2f> getBox(const cv::RotatedRect& rect);

cv::Mat matRotateClockWise180(cv::Mat src);

cv::Mat matRotateClockWise90(cv::Mat src);

cv::Mat getRotateCropImage(
        const cv::Mat& src,
        std::vector<cv::Point> box
);

cv::Mat adjustTargetImg(
        cv::Mat& src,
        int dstWidth,
        int dstHeight
);

std::vector<cv::Point2f> getMinBoxes(
        const cv::RotatedRect& boxRect,
        float& maxSideLen
);

float boxScoreFast(
        const std::vector<cv::Point2f>& boxes,
        const cv::Mat& pred
);

cv::RotatedRect unClip(
        std::vector<cv::Point2f> box,
        float unClipRatio
);

std::vector<float> substractMeanNormalize(
        const cv::Mat& src,
        const float* meanVals,
        const float* normVals
);

std::vector<int> getAngleIndexes(const std::vector<Angle>& angles);

BAAS_NAMESPACE_END

#endif // BAAS_CPP_OCR_OCRUTILS_H_
