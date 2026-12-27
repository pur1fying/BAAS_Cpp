#ifndef BAAS_CPP_OCR_OCRLITE_H_
#define BAAS_CPP_OCR_OCRLITE_H_

#include <memory>
#include <string>
#include <vector>

#include <opencv2/opencv.hpp>

#include "ocr/CrnnNet.h"
#include "ocr/DbNet.h"
#include "ocr/OcrStruct.h"

BAAS_NAMESPACE_BEGIN

class OcrLite {
public:
    OcrLite() = default;
    ~OcrLite() = default;

    void set_nets(
            std::shared_ptr<DbNet> db_net,
            std::shared_ptr<CrnnNet> crnn_net
    );

    void release_nets() noexcept;

    [[nodiscard]] bool has_db_net() const noexcept;

    [[nodiscard]] bool is_db_net_loaded() const noexcept;

    [[nodiscard]] std::string db_model_key() const;

    [[nodiscard]] std::string crnn_model_key() const;

    [[nodiscard]] bool degraded_to_cpu() const noexcept;

    [[nodiscard]] std::string degraded_reason() const;

    void get_text_boxes(
            const cv::Mat& img,
            std::vector<TextBox>& result
    ) const;

    [[nodiscard]] OcrResult detect(
            const cv::Mat& mat,
            int padding_val,
            int max_side_len,
            float box_score_thresh,
            float box_thresh,
            float un_clip_ratio,
            const std::vector<std::string>& candidates = {}
    ) const;

    void ocr_for_single_line(
            const cv::Mat& img,
            TextLine& text,
            const std::vector<std::string>& candidates = {}
    ) const;

    int padding = 50;
    const int maxSideLen = 1024;
    float boxScoreThresh = 0.5f;
    float boxThresh = 0.3f;
    const float unClipRatio = 1.6f;

private:
    [[nodiscard]] std::vector<cv::Mat> getPartImages(
            const cv::Mat& src,
            const std::vector<TextBox>& textBoxes
    ) const;

    [[nodiscard]] OcrResult detect_padded(
            const cv::Mat& src,
            const cv::Rect& originRect,
            const ScaleParam& scale,
            float box_score_thresh,
            float box_thresh,
            float un_clip_ratio,
            const std::vector<std::string>& candidates
    ) const;

    std::shared_ptr<DbNet> dbNet;
    std::shared_ptr<CrnnNet> crnnNet;
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_OCR_OCRLITE_H_
