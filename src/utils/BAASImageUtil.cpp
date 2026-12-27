#include "utils/BAASImageUtil.h"

#include <algorithm>
#include <cmath>
#include <fstream>
#include <limits>
#include <utility>
#include <vector>

#include <opencv2/imgcodecs.hpp>
#include <opencv2/imgproc.hpp>

#include "BAASExceptions.h"
#include "BAASTypes.h"
#include "log/BAASModuleLogger.h"
#include "utils/BAASTextUtil.h"

BAAS_NAMESPACE_BEGIN

namespace {

const auto kLog = baas_get_logger("util.image");

[[nodiscard]] bool scale_point_safe(
        const BAASPoint& position,
        double ratio,
        BAASPoint& out
) noexcept
{
    if (!std::isfinite(ratio) || ratio < 0.0) {
        return false;
    }
    const double sx = static_cast<double>(position.x) * ratio;
    const double sy = static_cast<double>(position.y) * ratio;
    const double min_i = static_cast<double>((std::numeric_limits<int>::min)());
    const double max_i = static_cast<double>((std::numeric_limits<int>::max)());
    if (!std::isfinite(sx) || !std::isfinite(sy) ||
        sx < min_i || sx > max_i || sy < min_i || sy > max_i) {
        return false;
    }
    out = BAASPoint{static_cast<int>(sx), static_cast<int>(sy)};
    return true;
}

} // namespace

cv::Mat read_bgr_image(const std::filesystem::path& file)
{
    std::ifstream input(file, std::ios::binary | std::ios::ate);
    const std::streamoff length = input.tellg();
    if (length <= 0 || length > 64 * 1024 * 1024) {
        throw PathError("Invalid image file or size");
    }
    input.seekg(0);
    std::vector<unsigned char> data(static_cast<std::size_t>(length));
    if (!input.read(reinterpret_cast<char*>(data.data()), length)) {
        throw PathError("Failed to read image");
    }
    auto image = cv::imdecode(data, cv::IMREAD_COLOR);
    if (image.empty()) {
        throw ValueError("Invalid image data");
    }
    return image;
}

bool BAASImageUtil::load(
        const std::filesystem::path& path,
        cv::Mat& dst
)
{
    try {
        dst = read_bgr_image(path);
        return true;
    } catch (const BAASException&) {
        return false;
    } catch (const cv::Exception&) {
        return false;
    }
}

cv::Mat BAASImageUtil::crop(
        const cv::Mat& src,
        const BAASRectangle region
)
{
    return crop(src, region.ul.x, region.ul.y, region.lr.x, region.lr.y);
}

cv::Mat BAASImageUtil::crop(
        const cv::Mat& src,
        int x1,
        int y1,
        int x2,
        int y2
)
{
    if (src.empty()) {
        throw ValueError("Invalid Crop Image Region: source image is empty.");
    }
    if (x1 < 0 || y1 < 0 || x1 >= x2 || y1 >= y2 || x2 > src.cols || y2 > src.rows) {
        throw ValueError(
                "Invalid Crop Image Region (" + std::to_string(x1) + ", " + std::to_string(y1) +
                ", " + std::to_string(x2) + ", " + std::to_string(y2) +
                ") for image size " + std::to_string(src.cols) + "x" + std::to_string(src.rows)
        );
    }
    return src(cv::Range(y1, y2), cv::Range(x1, x2));
}

void BAASImageUtil::resize(
        const cv::Mat& src,
        cv::Mat& dst,
        int width,
        int height
)
{
    if (src.empty() || width <= 0 || height <= 0) {
        throw ValueError("Invalid resize parameters: source must be non-empty and target size positive.");
    }
    cv::resize(src, dst, cv::Size(width, height), 0, 0, cv::INTER_CUBIC);
}

void BAASImageUtil::filter_rgb(
        cv::Mat& src,
        const cv::Scalar& min_scalar,
        const cv::Scalar& max_scalar
)
{
    if (src.empty()) {
        return;
    }
    cv::Mat mask;
    cv::Mat output;
    cv::Scalar min_bgr = min_scalar;
    cv::Scalar max_bgr = max_scalar;
    std::swap(min_bgr[0], min_bgr[2]);
    std::swap(max_bgr[0], max_bgr[2]);
    cv::inRange(src, min_bgr, max_bgr, mask);
    src.copyTo(output, mask);
    src = output;
}

void BAASImageUtil::crop_edge(
        cv::Mat& src,
        std::uint8_t enable,
        std::vector<int>& cnt,
        const cv::Scalar& min_scalar,
        const cv::Scalar& max_scalar,
        cv::Mat& dst
)
{
    cnt.assign(4, 0);
    if (src.empty()) {
        dst.release();
        return;
    }

    cv::Mat line;
    cv::Mat mask;
    if ((enable & 0b1000u) != 0u) {
        for (int i = 0; i < src.rows; ++i) {
            line = src.row(i);
            cv::inRange(line, min_scalar, max_scalar, mask);
            if (cv::countNonZero(mask) == src.cols) {
                ++cnt[0];
            } else {
                break;
            }
        }
    }

    if ((enable & 0b0100u) != 0u) {
        for (int i = src.rows - 1; i >= cnt[0]; --i) {
            line = src.row(i);
            cv::inRange(line, min_scalar, max_scalar, mask);
            if (cv::countNonZero(mask) == src.cols) {
                ++cnt[1];
            } else {
                break;
            }
        }
    }

    if ((enable & 0b0010u) != 0u) {
        for (int i = 0; i < src.cols; ++i) {
            line = src.col(i);
            cv::inRange(line, min_scalar, max_scalar, mask);
            if (cv::countNonZero(mask) == src.rows) {
                ++cnt[2];
            } else {
                break;
            }
        }
    }

    if ((enable & 0b0001u) != 0u) {
        for (int i = src.cols - 1; i >= cnt[2]; --i) {
            line = src.col(i);
            cv::inRange(line, min_scalar, max_scalar, mask);
            if (cv::countNonZero(mask) == src.rows) {
                ++cnt[3];
            } else {
                break;
            }
        }
    }

    const int x1 = cnt[2];
    const int y1 = cnt[0];
    const int x2 = src.cols - cnt[3];
    const int y2 = src.rows - cnt[1];
    if (x1 >= x2 || y1 >= y2) {
        dst.release();
        return;
    }
    crop(src, x1, y1, x2, y2).copyTo(dst);
}

bool BAASImageUtil::save(
        const cv::Mat& image,
        const std::string& imageName,
        const std::string& path,
        bool check
)
{
    if (image.empty()) {
        BAAS_LOG_ERROR(kLog, "image.save_empty", "name", imageName);
        return false;
    }
    const std::filesystem::path dir_path = BAASTextUtil::utf8_to_path(path);
    if (!dir_path.empty() && !std::filesystem::exists(dir_path)) {
        std::filesystem::create_directories(dir_path);
    }
    const std::filesystem::path save_path = dir_path / BAASTextUtil::utf8_to_path(imageName + ".png");
    std::vector<unsigned char> encoded;
    if (!cv::imencode(".png", image, encoded)) {
        BAAS_LOG_ERROR(kLog, "image.encode_failed", "path", save_path);
        return false;
    }
    std::ofstream out(save_path, std::ios::binary | std::ios::trunc);
    if (!out.is_open() ||
        !out.write(reinterpret_cast<const char*>(encoded.data()), static_cast<std::streamsize>(encoded.size()))) {
        BAAS_LOG_ERROR(kLog, "image.save_failed", "path", save_path);
        return false;
    }
    out.flush();
    if (check) {
        if (!std::filesystem::exists(save_path)) {
            BAAS_LOG_ERROR(kLog, "image.save_failed", "path", save_path);
            return false;
        }
        BAAS_LOG_INFO(kLog, "image.saved", "path", save_path);
    }
    return true;
}

bool BAASImageUtil::judge_rgb_range(
        const cv::Mat& target,
        const BAASPoint& position,
        const cv::Vec3b& min,
        const cv::Vec3b& max
)
{
    if (target.empty() || target.type() != CV_8UC3) {
        return false;
    }
    if (position.x < 0 || position.y < 0 ||
        position.x >= target.cols || position.y >= target.rows) {
        return false;
    }
    const cv::Vec3b& pixel = target.at<cv::Vec3b>(position.y, position.x); // BGR
    return pixel[0] >= min[2] &&
           pixel[0] <= max[2] &&
           pixel[1] >= min[1] &&
           pixel[1] <= max[1] &&
           pixel[2] >= min[0] &&
           pixel[2] <= max[0];
}

bool BAASImageUtil::judge_rgb_range(
        const cv::Mat& target,
        const BAASPoint& position,
        const cv::Vec3b& min,
        const cv::Vec3b& max,
        double ratio
)
{
    BAASPoint scaled{0, 0};
    if (!scale_point_safe(position, ratio, scaled)) {
        return false;
    }
    return judge_rgb_range(target, scaled, min, max);
}

// Any in-bounds pixel in the neighborhood satisfying the range returns true.
bool BAASImageUtil::judge_rgb_range(
        const cv::Mat& target,
        const BAASPoint& position,
        const cv::Vec3b& min,
        const cv::Vec3b& max,
        bool checkAround,
        int aroundRange
)
{
    if (target.empty() || target.type() != CV_8UC3) {
        return false;
    }
    if (!checkAround) {
        return judge_rgb_range(target, position, min, max);
    }

    const int range = (std::max)(0, aroundRange);
    const std::int64_t x_min = (std::max)(
            static_cast<std::int64_t>(0),
            static_cast<std::int64_t>(position.x) - static_cast<std::int64_t>(range)
    );
    const std::int64_t x_max = (std::min)(
            static_cast<std::int64_t>(target.cols - 1),
            static_cast<std::int64_t>(position.x) + static_cast<std::int64_t>(range)
    );
    const std::int64_t y_min = (std::max)(
            static_cast<std::int64_t>(0),
            static_cast<std::int64_t>(position.y) - static_cast<std::int64_t>(range)
    );
    const std::int64_t y_max = (std::min)(
            static_cast<std::int64_t>(target.rows - 1),
            static_cast<std::int64_t>(position.y) + static_cast<std::int64_t>(range)
    );
    if (x_min > x_max || y_min > y_max) {
        return false;
    }

    for (std::int64_t x = x_min; x <= x_max; ++x) {
        for (std::int64_t y = y_min; y <= y_max; ++y) {
            if (judge_rgb_range(
                        target,
                        BAASPoint{static_cast<int>(x), static_cast<int>(y)},
                        min,
                        max
                )) {
                return true;
            }
        }
    }
    return false;
}

bool BAASImageUtil::judge_rgb_range(
        const cv::Mat& target,
        const BAASPoint& position,
        const cv::Vec3b& min,
        const cv::Vec3b& max,
        double ratio,
        bool checkAround,
        int aroundRange
)
{
    BAASPoint scaled{0, 0};
    if (!scale_point_safe(position, ratio, scaled)) {
        return false;
    }
    return judge_rgb_range(target, scaled, min, max, checkAround, aroundRange);
}

cv::Vec3b BAASImageUtil::get_region_mean_rgb(
        const cv::Mat& target,
        const BAASRectangle& region
)
{
    const cv::Mat roi = crop(target, region);
    return get_mean_rgb(roi);
}

cv::Vec3b BAASImageUtil::get_region_mean_rgb(
        const cv::Mat& target,
        const cv::Rect& region
)
{
    const cv::Mat roi = crop(
            target,
            region.x,
            region.y,
            region.x + region.width,
            region.y + region.height
    );
    return get_mean_rgb(roi);
}

void BAASImageUtil::filter_region_rgb(
        cv::Mat& src,
        BAASRectangle region,
        const cv::Scalar& min_scalar,
        const cv::Scalar& max_scalar
)
{
    src = crop(src, region);
    filter_rgb(src, min_scalar, max_scalar);
}

cv::Vec3b BAASImageUtil::calc_abs_diff(
        const cv::Vec3b& a,
        const cv::Vec3b& b
)
{
    cv::Vec3b diff;
    diff[0] = (a[0] > b[0]) ? static_cast<unsigned char>(a[0] - b[0])
                            : static_cast<unsigned char>(b[0] - a[0]);
    diff[1] = (a[1] > b[1]) ? static_cast<unsigned char>(a[1] - b[1])
                            : static_cast<unsigned char>(b[1] - a[1]);
    diff[2] = (a[2] > b[2]) ? static_cast<unsigned char>(a[2] - b[2])
                            : static_cast<unsigned char>(b[2] - a[2]);
    return diff;
}

cv::Vec3b BAASImageUtil::get_region_not_black_mean_rgb(const cv::Mat& target)
{
    if (target.empty() || target.channels() < 3) {
        return cv::Vec3b{0, 0, 0};
    }
    std::vector<cv::Mat> channels(static_cast<std::size_t>(target.channels()));
    cv::split(target, channels);
    double sum[3] = {0.0, 0.0, 0.0};
    for (int i = 0; i < 3; ++i) {
        sum[i] = cv::sum(channels[static_cast<std::size_t>(i)])[0];
        const int cnt = cv::countNonZero(channels[static_cast<std::size_t>(i)]);
        if (cnt > 0 && sum[i] != 0.0) {
            sum[i] /= static_cast<double>(cnt);
        } else {
            sum[i] = 0.0;
        }
    }
    return cv::Vec3b{
            static_cast<unsigned char>(sum[2]),
            static_cast<unsigned char>(sum[1]),
            static_cast<unsigned char>(sum[0])
    };
}

void BAASImageUtil::gen_not_black_region_mask(
        const cv::Mat& src,
        cv::Mat& mask
)
{
    if (src.empty()) {
        mask.release();
        return;
    }
    cv::inRange(src, cv::Scalar(0, 0, 0), cv::Scalar(0, 0, 0), mask);
    cv::bitwise_not(mask, mask);
}

BAAS_NAMESPACE_END
