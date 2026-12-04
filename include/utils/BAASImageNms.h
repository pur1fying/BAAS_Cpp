#ifndef BAAS_CPP_UTILS_BAASIMAGENMS_H_
#define BAAS_CPP_UTILS_BAASIMAGENMS_H_

#include <vector>

#include <opencv2/core.hpp>

#include "core_defines.h"

BAAS_NAMESPACE_BEGIN

void nms_boxes(
        const std::vector<cv::Rect>& boxes,
        const std::vector<float>& scores,
        float score_threshold,
        float nms_threshold,
        std::vector<int>& indices,
        float eta = 1.0f,
        int top_k = 0
);

BAAS_NAMESPACE_END

#endif // BAAS_CPP_UTILS_BAASIMAGENMS_H_
