#ifndef BAAS_CPP_UTILS_BAASIMAGEUTIL_H_
#define BAAS_CPP_UTILS_BAASIMAGEUTIL_H_

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

#include <opencv2/core.hpp>

#include "core_defines.h"
#include "utils/BAASImageNms.h"

BAAS_NAMESPACE_BEGIN

cv::Mat read_bgr_image(const std::filesystem::path& file);

struct BAASPoint;
struct BAASRectangle;

class BAASImageUtil {
public:
    static bool load(
            const std::filesystem::path& path,
            cv::Mat& dst
    );

    static bool save(
            const cv::Mat& image,
            const std::string& imageName,
            const std::string& path,
            bool check = true
    );

    static cv::Mat crop(
            const cv::Mat& src,
            BAASRectangle region
    );

    static cv::Mat crop(
            const cv::Mat& src,
            int x1,
            int y1,
            int x2,
            int y2
    );

    static void resize(
            const cv::Mat& src,
            cv::Mat& dst,
            int width,
            int height
    );

    static void filter_region_rgb(
            cv::Mat& src,
            BAASRectangle region,
            const cv::Scalar& min_scalar,
            const cv::Scalar& max_scalar
    );

    static void filter_rgb(
            cv::Mat& src,
            const cv::Scalar& min_scalar,
            const cv::Scalar& max_scalar
    );

    // Crop image edge matching [min_scalar, max_scalar].
    // enable bits: 0b1000 top, 0b0100 bottom, 0b0010 left, 0b0001 right.
    static void crop_edge(
            cv::Mat& src,
            std::uint8_t enable,
            std::vector<int>& cnt,
            const cv::Scalar& min_scalar,
            const cv::Scalar& max_scalar,
            cv::Mat& dst
    );

    static void gen_not_black_region_mask(
            const cv::Mat& src,
            cv::Mat& mask
    );

    inline static void nms_boxes(
            const std::vector<cv::Rect>& boxes,
            const std::vector<float>& scores,
            float score_threshold,
            float nms_threshold,
            std::vector<int>& indices,
            float eta = 1.0f,
            int top_k = 0
    )
    {
        baas::nms_boxes(boxes, scores, score_threshold, nms_threshold, indices, eta, top_k);
    }

    static bool judge_rgb_range(
            const cv::Mat& target,
            const BAASPoint& position,
            const cv::Vec3b& min,
            const cv::Vec3b& max
    );

    static bool judge_rgb_range(
            const cv::Mat& target,
            const BAASPoint& position,
            const cv::Vec3b& min,
            const cv::Vec3b& max,
            double ratio
    );

    static bool judge_rgb_range(
            const cv::Mat& target,
            const BAASPoint& position,
            const cv::Vec3b& min,
            const cv::Vec3b& max,
            bool checkAround,
            int aroundRange = 1
    );

    static bool judge_rgb_range(
            const cv::Mat& target,
            const BAASPoint& position,
            const cv::Vec3b& min,
            const cv::Vec3b& max,
            double ratio,
            bool checkAround,
            int aroundRange = 1
    );

    static cv::Vec3b get_region_mean_rgb(
            const cv::Mat& target,
            const BAASRectangle& region
    );

    static cv::Vec3b get_region_mean_rgb(
            const cv::Mat& target,
            const cv::Rect& region
    );

    static cv::Vec3b get_region_not_black_mean_rgb(const cv::Mat& target);

    static cv::Vec3b calc_abs_diff(
            const cv::Vec3b& a,
            const cv::Vec3b& b
    );

    inline static cv::Vec3b get_mean_rgb(const cv::Mat& target)
    {
        if (target.empty()) {
            return cv::Vec3b{0, 0, 0};
        }
        const cv::Scalar m = cv::mean(target);
        return cv::Vec3b{
                static_cast<unsigned char>(m[2]),
                static_cast<unsigned char>(m[1]),
                static_cast<unsigned char>(m[0])
        };
    }
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_UTILS_BAASIMAGEUTIL_H_
