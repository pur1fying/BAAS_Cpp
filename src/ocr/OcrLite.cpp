#include "ocr/OcrLite.h"

#include <algorithm>
#include <cstddef>
#include <utility>
#include <vector>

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

std::vector<TextBox> run_db_net(
        const DbNet* db_net,
        cv::Mat src,
        ScaleParam scale,
        float box_score_thresh,
        float box_thresh,
        float un_clip_ratio
)
{
    return db_net->getTextBoxes(src, scale, box_score_thresh, box_thresh, un_clip_ratio);
}

std::vector<Angle> run_angle_net(
        const AngleNet* angle_net,
        std::vector<cv::Mat> part_images,
        bool do_angle,
        bool most_angle
)
{
    return angle_net->getAngles(part_images, do_angle, most_angle);
}

std::vector<TextLine> run_crnn_lines_with_candidates(
        const CrnnNet* crnn_net,
        std::vector<cv::Mat> part_images,
        std::vector<std::string> candidates
)
{
    return crnn_net->getTextLines(part_images, candidates);
}

std::vector<TextLine> run_crnn_lines(
        const CrnnNet* crnn_net,
        std::vector<cv::Mat> part_images
)
{
    return crnn_net->getTextLines(part_images);
}

TextLine run_crnn_single_with_indexes(
        const CrnnNet* crnn_net,
        cv::Mat src,
        std::vector<std::size_t> enabled_indexes
)
{
    return crnn_net->getTextLine(src, enabled_indexes);
}

TextLine run_crnn_single(
        const CrnnNet* crnn_net,
        cv::Mat src
)
{
    return crnn_net->getTextLine(src);
}

} // namespace

void OcrLite::set_nets(
        std::shared_ptr<DbNet> db_net,
        std::shared_ptr<AngleNet> angle_net,
        std::shared_ptr<CrnnNet> crnn_net
)
{
    dbNet = std::move(db_net);
    angleNet = std::move(angle_net);
    crnnNet = std::move(crnn_net);
}

void OcrLite::release_nets() noexcept
{
    dbNet.reset();
    angleNet.reset();
    crnnNet.reset();
}

std::string OcrLite::db_model_key() const
{
    return dbNet ? dbNet->getModelPath().string() : std::string();
}

std::string OcrLite::angle_model_key() const
{
    return angleNet ? angleNet->getModelPath().string() : std::string();
}

std::string OcrLite::crnn_model_key() const
{
    return crnnNet ? crnnNet->get_joined_path() : std::string();
}

OcrResult OcrLite::detectImageBytes(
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
) const
{
    std::vector<std::uint8_t> vecData(data, data + dataLength);
    cv::Mat originSrc = cv::imdecode(vecData, grey == 1 ? cv::IMREAD_GRAYSCALE : cv::IMREAD_COLOR);
    return detect(
            originSrc,
            padding_val,
            max_side_len,
            box_score_thresh,
            box_thresh,
            un_clip_ratio,
            do_angle,
            most_angle
    );
}

OcrResult OcrLite::detectBitmap(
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
) const
{
    cv::Mat rawBitmap(height, width, CV_8UC(channels), bitmapData);
    cv::Mat originSrc;
    if (channels > 3) {
        cv::cvtColor(rawBitmap, originSrc, cv::COLOR_RGBA2BGR);
    } else if (channels == 3) {
        cv::cvtColor(rawBitmap, originSrc, cv::COLOR_RGB2BGR);
    } else {
        originSrc = rawBitmap.clone();
    }
    return detect(
            originSrc,
            padding_val,
            max_side_len,
            box_score_thresh,
            box_thresh,
            un_clip_ratio,
            do_angle,
            most_angle
    );
}

void OcrLite::get_text_boxes(
        const cv::Mat& img,
        std::vector<TextBox>& result
) const
{
    cv::Mat originSrc = img;
    const int originMaxSide = (std::max)(originSrc.cols, originSrc.rows);
    int resize = (maxSideLen <= 0 || maxSideLen > originMaxSide) ? originMaxSide : maxSideLen;
    resize += 2 * padding;
    cv::Mat paddingSrc = makePadding(originSrc, padding);
    ScaleParam scale = getScaleParam(paddingSrc, resize);
    result = dbNet->getTextBoxes(paddingSrc, scale, boxScoreThresh, boxThresh, unClipRatio);
    for (auto& textBox : result) {
        for (auto& point : textBox.boxPoint) {
            point.x = (std::min)((std::max)(point.x - padding, 0), originSrc.cols - 1);
            point.y = (std::min)((std::max)(point.y - padding, 0), originSrc.rows - 1);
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
        bool do_angle,
        bool most_angle,
        const std::vector<std::string>& candidates,
        ThreadPool* pool
) const
{
    cv::Mat originSrc = mat;
    const int originMaxSide = (std::max)(originSrc.cols, originSrc.rows);
    int resize = (max_side_len <= 0 || max_side_len > originMaxSide) ? originMaxSide : max_side_len;
    resize += 2 * padding_val;
    cv::Rect paddingRect(padding_val, padding_val, originSrc.cols, originSrc.rows);
    cv::Mat paddingSrc = makePadding(originSrc, padding_val);
    ScaleParam scale = getScaleParam(paddingSrc, resize);
    return detect_padded(
            paddingSrc,
            paddingRect,
            scale,
            box_score_thresh,
            box_thresh,
            un_clip_ratio,
            do_angle,
            most_angle,
            candidates,
            pool
    );
}

void OcrLite::ocr_for_single_line(
        const cv::Mat& img,
        TextLine& text,
        const std::vector<std::string>& candidates,
        ThreadPool* pool
) const
{
    const double startCrnnTime = getCurrentTime();
    if (candidates.empty()) {
        if (pool != nullptr) {
            text = pool->submit(run_crnn_single, crnnNet.get(), img).get();
        } else {
            text = crnnNet->getTextLine(img);
        }
    } else {
        std::vector<std::size_t> enabledIndexes;
        crnnNet->getTextIndexes(candidates, enabledIndexes);
        if (pool != nullptr) {
            text = pool->submit(run_crnn_single_with_indexes, crnnNet.get(), img, enabledIndexes).get();
        } else {
            text = crnnNet->getTextLine(img, enabledIndexes);
        }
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
) const
{
    const double startTime = getCurrentTime();
    std::vector<TextBox> textBoxes;
    if (pool != nullptr) {
        textBoxes = pool->submit(
                run_db_net,
                dbNet.get(),
                src,
                scale,
                box_score_thresh,
                box_thresh,
                un_clip_ratio
        ).get();
    } else {
        textBoxes = dbNet->getTextBoxes(src, scale, box_score_thresh, box_thresh, un_clip_ratio);
    }

    const double dbNetTime = getCurrentTime() - startTime;
    std::vector<cv::Mat> partImages = getPartImages(src, textBoxes);

    std::vector<Angle> angles;
    if (pool != nullptr) {
        angles = pool->submit(
                run_angle_net,
                angleNet.get(),
                partImages,
                do_angle,
                most_angle
        ).get();
    } else {
        angles = angleNet->getAngles(partImages, do_angle, most_angle);
    }

    for (std::size_t i = 0; i < partImages.size(); ++i) {
        if (angles[i].index == 1) {
            partImages.at(i) = matRotateClockWise180(partImages[i]);
        }
    }

    std::vector<TextLine> textLines;
    if (!candidates.empty()) {
        if (pool != nullptr) {
            textLines = pool->submit(
                    run_crnn_lines_with_candidates,
                    crnnNet.get(),
                    partImages,
                    candidates
            ).get();
        } else {
            textLines = crnnNet->getTextLines(partImages, candidates);
        }
    } else {
        if (pool != nullptr) {
            textLines = pool->submit(
                    run_crnn_lines,
                    crnnNet.get(),
                    partImages
            ).get();
        } else {
            textLines = crnnNet->getTextLines(partImages);
        }
    }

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
        textBlocks.push_back(TextBlock{
                std::move(boxPoint),
                textBoxes[i].score,
                angles[i].index,
                angles[i].score,
                angles[i].time,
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
