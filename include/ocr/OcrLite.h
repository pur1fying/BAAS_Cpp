#ifndef BAAS_CPP_OCR_OCRLITE_H_
#define BAAS_CPP_OCR_OCRLITE_H_

#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

#include <opencv2/opencv.hpp>

#include "BAASLogger.h"
#include "ThreadPool.h"
#include "ocr/AngleNet.h"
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
            std::shared_ptr<AngleNet> angle_net,
            std::shared_ptr<CrnnNet> crnn_net
    );

    void release_nets() noexcept;

    [[nodiscard]] std::string db_model_key() const;

    [[nodiscard]] std::string angle_model_key() const;

    [[nodiscard]] std::string crnn_model_key() const;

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
            bool do_angle,
            bool most_angle,
            const std::vector<std::string>& candidates = {},
            ThreadPool* pool = nullptr
    ) const;

    void ocr_for_single_line(
            const cv::Mat& img,
            TextLine& text,
            const std::vector<std::string>& candidates = {},
            ThreadPool* pool = nullptr
    ) const;

    [[nodiscard]] OcrResult detectImageBytes(
            const std::uint8_t* data,
            long dataLength,
            int grey,
            int padding_val,
            int max_side_len,
            float box_score_thresh,
            float box_thresh,
            float un_clip_ratio,
            bool do_angle,
            bool most_angle
    ) const;

    [[nodiscard]] OcrResult detectBitmap(
            std::uint8_t* bitmapData,
            int width,
            int height,
            int channels,
            int padding_val,
            int max_side_len,
            float box_score_thresh,
            float box_thresh,
            float un_clip_ratio,
            bool do_angle,
            bool most_angle
    ) const;

    int padding = 50;
    const int maxSideLen = 1024;
    float boxScoreThresh = 0.5f;
    float boxThresh = 0.3f;
    const float unClipRatio = 1.6f;
    const bool doAngle = true;
    const int flagDoAngle = 1;
    const bool mostAngle = true;
    const int flagMostAngle = 1;

private:
    [[nodiscard]] std::vector<cv::Mat> getPartImages(
            const cv::Mat& src,
            const std::vector<TextBox>& textBoxes
    ) const;

    [[nodiscard]] OcrResult detect_padded(
            cv::Mat& src,
            const cv::Rect& originRect,
            const ScaleParam& scale,
            float box_score_thresh,
            float box_thresh,
            float un_clip_ratio,
            bool do_angle,
            bool most_angle,
            const std::vector<std::string>& candidates,
            ThreadPool* pool
    ) const;

    std::shared_ptr<DbNet> dbNet;
    std::shared_ptr<AngleNet> angleNet;
    std::shared_ptr<CrnnNet> crnnNet;
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_OCR_OCRLITE_H_
