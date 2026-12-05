#ifndef BAAS_CPP_OCR_OCRSTRUCT_H_
#define BAAS_CPP_OCR_OCRSTRUCT_H_

#include <string>
#include <vector>

#include <opencv2/core/types.hpp>

#include "core_defines.h"

BAAS_NAMESPACE_BEGIN

struct ScaleParam {
    int srcWidth = 0;
    int srcHeight = 0;
    int dstWidth = 0;
    int dstHeight = 0;
    float ratioWidth = 1.0f;
    float ratioHeight = 1.0f;
};

struct TextBox {
    std::vector<cv::Point> boxPoint;
    float score = 0.0f;
};

struct Angle {
    int index = -1;
    float score = 0.0f;
    double time = 0.0;
};

struct TextLine {
    std::string text;
    std::vector<float> charScores;
    double time = 0.0;
};

struct TextBlock {
    std::vector<cv::Point> boxPoint;
    float boxScore = 0.0f;
    int angleIndex = -1;
    float angleScore = 0.0f;
    double angleTime = 0.0;
    std::string text;
    std::vector<float> charScores;
    double crnnTime = 0.0;
};

struct OcrResult {
    double dbNetTime = 0.0;
    std::vector<TextBlock> textBlocks;
    double detectTime = 0.0;
    std::string strRes;
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_OCR_OCRSTRUCT_H_
