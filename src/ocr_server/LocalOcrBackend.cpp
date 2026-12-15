#include "ocr_server/LocalOcrBackend.h"

#include <algorithm>
#include <stdexcept>

#include "ocr/BAASOCR.h"

BAAS_NAMESPACE_BEGIN

void LocalOcrBackend::init_languages(const std::vector<std::string>& languages)
{
    const auto codes = BAASOCR::shared().init(languages);
    if (std::find(codes.begin(), codes.end(), 0) != codes.end()) {
        throw std::runtime_error("Local OCR initialization failed");
    }
}

TextLine LocalOcrBackend::ocr_for_single_line(
        const std::string& language,
        const cv::Mat& image,
        const std::string& candidates
)
{
    TextLine result;
    BAASOCR::shared().ocr_for_single_line(language, image, result, "", nullptr, candidates);
    return result;
}

OcrResult LocalOcrBackend::ocr(
        const std::string& language,
        const cv::Mat& image,
        const std::string& candidates
)
{
    OcrResult result;
    BAASOCR::shared().ocr(language, image, result, nullptr, candidates);
    return result;
}

BAAS_NAMESPACE_END
