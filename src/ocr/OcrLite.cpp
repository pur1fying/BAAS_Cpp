#include "ocr/OcrLite.h"

#include <algorithm>
#include <cstddef>
#include <utility>
#include <vector>

#include "BAASExceptions.h"
#include "ocr/OcrUtils.h"

BAAS_NAMESPACE_BEGIN

namespace {

cv::Mat makePadding(
        const cv::Mat& src,
        int padding
)
{
    if (padding <= 0) {
        return src.clone();
    }
    const cv::Scalar paddingScalar = {255, 255, 255};
    cv::Mat paddingSrc;
    cv::copyMakeBorder(
            src,
            paddingSrc,
            padding,
            padding,
            padding,
            padding,
            cv::BORDER_ISOLATED,
            paddingScalar
    );
    return paddingSrc;
}

} // namespace

void OcrLite::set_nets(
        std::shared_ptr<DbNet> db_net,
        std::shared_ptr<CrnnNet> crnn_net
)
{
    dbNet = std::move(db_net);
    crnnNet = std::move(crnn_net);
}

void OcrLite::release_nets() noexcept
{
    dbNet.reset();
    crnnNet.reset();
}

bool OcrLite::has_db_net() const noexcept
{
    return dbNet != nullptr;
}

bool OcrLite::is_db_net_loaded() const noexcept
{
    return dbNet != nullptr && dbNet->is_initialized();
}

std::string OcrLite::db_model_key() const
{
    return dbNet ? dbNet->cache_key() : std::string();
}

std::string OcrLite::crnn_model_key() const
{
    return crnnNet ? crnnNet->cache_key() : std::string();
}

bool OcrLite::degraded_to_cpu() const noexcept
{
    return (crnnNet != nullptr && crnnNet->degraded_to_cpu()) ||
           (dbNet != nullptr && dbNet->degraded_to_cpu());
}

std::string OcrLite::degraded_reason() const
{
    if (crnnNet != nullptr && crnnNet->degraded_to_cpu()) {
        return crnnNet->degraded_reason();
    }
    if (dbNet != nullptr && dbNet->degraded_to_cpu()) {
        return dbNet->degraded_reason();
    }
    return {};
}

void OcrLite::get_text_boxes(
        const cv::Mat& img,
        std::vector<TextBox>& result
) const
{
    if (dbNet == nullptr) {
        throw RuntimeError("OCR profile has no DbNet configured (only_rec mode)");
    }
    const int originMaxSide = (std::max)(img.cols, img.rows);
    int resize = (maxSideLen <= 0 || maxSideLen > originMaxSide) ? originMaxSide : maxSideLen;
    resize += 2 * padding;
    const cv::Mat paddingSrc = makePadding(img, padding);
    const ScaleParam scale = getScaleParam(paddingSrc, resize);
    result = dbNet->getTextBoxes(paddingSrc, scale, boxScoreThresh, boxThresh, unClipRatio);
    for (auto& textBox : result) {
        for (auto& point : textBox.boxPoint) {
            point.x = (std::min)((std::max)(point.x - padding, 0), img.cols - 1);
            point.y = (std::min)((std::max)(point.y - padding, 0), img.rows - 1);
        }
    }
}

OcrResult OcrLite::detect(
        const cv::Mat& mat,
        int padding_val,
        int max_side_len,
        float box_score_thresh,
        float box_thresh,
        float un_clip_ratio,
        const std::vector<std::string>& candidates
) const
{
    const int originMaxSide = (std::max)(mat.cols, mat.rows);
    int resize = (max_side_len <= 0 || max_side_len > originMaxSide) ? originMaxSide : max_side_len;
    resize += 2 * padding_val;
    const cv::Rect paddingRect(padding_val, padding_val, mat.cols, mat.rows);
    const cv::Mat paddingSrc = makePadding(mat, padding_val);
    const ScaleParam scale = getScaleParam(paddingSrc, resize);
    return detect_padded(
            paddingSrc,
            paddingRect,
            scale,
            box_score_thresh,
            box_thresh,
            un_clip_ratio,
            candidates
    );
}

void OcrLite::ocr_for_single_line(
        const cv::Mat& img,
        TextLine& text,
        const std::vector<std::string>& candidates
) const
{
    if (crnnNet == nullptr) {
        throw RuntimeError("OCR profile has no CrnnNet configured");
    }
    const double startCrnnTime = getCurrentTime();
    if (candidates.empty()) {
        text = crnnNet->getTextLine(img);
    } else {
        std::vector<std::size_t> enabledIndexes;
        crnnNet->getTextIndexes(candidates, enabledIndexes);
        text = crnnNet->getTextLine(img, enabledIndexes);
    }
    text.time = getCurrentTime() - startCrnnTime;
}

std::vector<cv::Mat> OcrLite::getPartImages(
        const cv::Mat& src,
        const std::vector<TextBox>& textBoxes
) const
{
    std::vector<cv::Mat> partImages;
    partImages.reserve(textBoxes.size());
    for (const auto& box : textBoxes) {
        partImages.emplace_back(getRotateCropImage(src, box.boxPoint));
    }
    return partImages;
}

OcrResult OcrLite::detect_padded(
        const cv::Mat& src,
        const cv::Rect& originRect,
        const ScaleParam& scale,
        float box_score_thresh,
        float box_thresh,
        float un_clip_ratio,
        const std::vector<std::string>& candidates
) const
{
    if (dbNet == nullptr) {
        throw RuntimeError("OCR profile has no DbNet configured (only_rec mode)");
    }
    if (crnnNet == nullptr) {
        throw RuntimeError("OCR profile has no CrnnNet configured");
    }
    const double startTime = getCurrentTime();
    const std::vector<TextBox> textBoxes = dbNet->getTextBoxes(
            src,
            scale,
            box_score_thresh,
            box_thresh,
            un_clip_ratio
    );
    const double dbNetTime = getCurrentTime() - startTime;
    const std::vector<cv::Mat> partImages = getPartImages(src, textBoxes);

    const std::vector<TextLine> textLines = !candidates.empty()
            ? crnnNet->getTextLines(partImages, candidates)
            : crnnNet->getTextLines(partImages);

    std::vector<TextBlock> textBlocks;
    textBlocks.reserve(textLines.size());
    const int pad = originRect.x;
    for (std::size_t i = 0; i < textLines.size(); ++i) {
        std::vector<cv::Point> boxPoint(4);
        boxPoint[0] = cv::Point(
                (std::max)(textBoxes[i].boxPoint[0].x - pad, 0),
                (std::max)(textBoxes[i].boxPoint[0].y - pad, 0)
        );
        boxPoint[1] = cv::Point(
                (std::min)(textBoxes[i].boxPoint[1].x - pad, src.cols - 1),
                (std::max)(textBoxes[i].boxPoint[1].y - pad, 0)
        );
        boxPoint[2] = cv::Point(
                (std::min)(textBoxes[i].boxPoint[2].x - pad, src.cols - 1),
                (std::min)(textBoxes[i].boxPoint[2].y - pad, src.rows - 1)
        );
        boxPoint[3] = cv::Point(
                (std::max)(textBoxes[i].boxPoint[3].x - pad, 0),
                (std::min)(textBoxes[i].boxPoint[3].y - pad, src.rows - 1)
        );
        // AngleNet has been removed; populate default upright metadata for JSON protocol compatibility.
        textBlocks.push_back(TextBlock{
                std::move(boxPoint),
                textBoxes[i].score,
                0,
                1.0f,
                0.0,
                textLines[i].text,
                textLines[i].charScores,
                textLines[i].time
        });
    }

    const double endTime = getCurrentTime();
    std::string strRes;
    for (const auto& textBlock : textBlocks) {
        if (textBlock.text.empty()) {
            continue;
        }
        strRes.append(textBlock.text);
        strRes.append("\n");
    }

    return OcrResult{dbNetTime, std::move(textBlocks), endTime - startTime, std::move(strRes)};
}

BAAS_NAMESPACE_END
