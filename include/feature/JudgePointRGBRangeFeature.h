#ifndef BAAS_CPP_FEATURE_JUDGEPOINTRGBRANGEFEATURE_H_
#define BAAS_CPP_FEATURE_JUDGEPOINTRGBRANGEFEATURE_H_

#include <format>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include <opencv2/opencv.hpp>

#include "BAASExceptions.h"
#include "BAASImageResource.h"
#include "feature/BaseFeature.h"

#define BAAS_JUDGE_POINT_RGB_RANGE_FEATURE 2

BAAS_NAMESPACE_BEGIN

class JudgePointRGBRangeFeature : public BaseFeature {
private:
    struct RGBInfo {
        BAASPoint p;
        cv::Vec3b _min;
        cv::Vec3b _max;

        static constexpr auto _p_format = "({:>4},{:>4})";
        static constexpr auto _rgb_format = "({:>3},{:>3},{:>3},{:>3},{:>3},{:>3})";

        [[nodiscard]] std::string get_position() const
        {
            return std::format(_p_format, p.x, p.y);
        }

        [[nodiscard]] std::string get_rgb_range() const
        {
            return std::format(_rgb_format, _min[0], _max[0], _min[1], _max[1], _min[2], _max[2]);
        }
    };

    static void _decode_single_rgb_info(
            const nlohmann::json& j,
            std::vector<RGBInfo>& out
    );

public:
    enum Op {
        ALL,
        ANY,
        ALL_NOT,
        ANY_NOT
    };

    static const std::map<int, Op> op_map;

    explicit JudgePointRGBRangeFeature(std::unique_ptr<BAASConfig> feature_config);

    void show() const override;

    bool appear(
            const FeatureContext& context,
            FeatureMatchResult& output
    ) const override;

    [[nodiscard]] double self_average_cost(const FeatureContext& context) const override;

private:
    Op _op = Op::ALL;
    bool check_around = false;
    int around_range = 0;
    int feature_direction = 0;
    std::map<std::string, std::vector<RGBInfo>> rgb_info;
};

class JudgePointRGBRangeFeatureError : public BAASException {
public:
    explicit JudgePointRGBRangeFeatureError(const std::string& message)
        : BAASException(message)
    {
    }
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_FEATURE_JUDGEPOINTRGBRANGEFEATURE_H_
