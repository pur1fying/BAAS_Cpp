#ifndef BAAS_CPP_OCR_SERVER_LOCALOCRBACKEND_H_
#define BAAS_CPP_OCR_SERVER_LOCALOCRBACKEND_H_

#include "ocr_server/IOcrBackend.h"

BAAS_NAMESPACE_BEGIN

class LocalOcrBackend final : public IOcrBackend {
public:
    void init_languages(const std::vector<std::string>& languages) override;
    TextLine ocr_for_single_line(
            const std::string& language,
            const cv::Mat& image,
            const std::string& candidates
    ) override;
    OcrResult ocr(
            const std::string& language,
            const cv::Mat& image,
            const std::string& candidates
    ) override;
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_OCR_SERVER_LOCALOCRBACKEND_H_
