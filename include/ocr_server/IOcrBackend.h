#ifndef BAAS_CPP_OCR_SERVER_IOCRBACKEND_H_
#define BAAS_CPP_OCR_SERVER_IOCRBACKEND_H_

#include <string>
#include <vector>

#include <opencv2/core/mat.hpp>

#include "core_defines.h"
#include "ocr/OcrStruct.h"

BAAS_NAMESPACE_BEGIN

class IOcrBackend {
public:
    virtual ~IOcrBackend() = default;

    virtual void init_languages(const std::vector<std::string>& languages) = 0;
    virtual TextLine ocr_for_single_line(
            const std::string& language,
            const cv::Mat& image,
            const std::string& candidates
    ) = 0;
    virtual OcrResult ocr(
            const std::string& language,
            const cv::Mat& image,
            const std::string& candidates
    ) = 0;
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_OCR_SERVER_IOCRBACKEND_H_
