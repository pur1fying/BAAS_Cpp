#include "feature/JudgePointRGBRangeFeature.h"

#include <cstddef>

#include "log/BAASModuleLogger.h"
#include "utils/BAASImageUtil.h"

BAAS_NAMESPACE_BEGIN

namespace {

const auto kLog = baas_get_logger("feature.rgb_range");

} // namespace

const std::map<int, JudgePointRGBRangeFeature::Op> JudgePointRGBRangeFeature::op_map = {
    {0, Op::ALL},
    {1, Op::ANY},
    {2, Op::ALL_NOT},
    {3, Op::ANY_NOT}
};

JudgePointRGBRangeFeature::JudgePointRGBRangeFeature(std::unique_ptr<BAASConfig> feature_config)
    : BaseFeature(std::move(feature_config))
{
    const nlohmann::json& j = config->get_config();
    check_around = config->getBool("check_around", false);
    around_range = config->getInt("around_range", 0);
    if (!j.is_object() || !j.contains("rgb_range") || !j["rgb_range"].is_object()) {
        throw JudgePointRGBRangeFeatureError("rgb_range Feature format error");
    }

    std::vector<RGBInfo> temp_rgb_info_vec;
    for (const auto& item : j["rgb_range"].items()) {
        _decode_single_rgb_info(item.value(), temp_rgb_info_vec);
        rgb_info[item.key()] = temp_rgb_info_vec;
    }

    feature_direction = config->getInt("direction", 0);
    const int t_op = config->getInt("op", 0);
    auto it = op_map.find(t_op);
    if (it == op_map.end()) {
        throw JudgePointRGBRangeFeatureError(
                "Invalid [ JudgePointRGBRangeFeature ] Op [ " + std::to_string(t_op) + " ]"
        );
    }
    _op = it->second;
}

bool JudgePointRGBRangeFeature::appear(
        const FeatureContext& context,
        FeatureMatchResult& output
) const
{
    output.clear();

    const cv::Mat& image = context.native_image();
    if (image.empty()) {
        return false;
    }

    const int dir = (image.cols > image.rows) ? 0 : 1;
    if (dir != feature_direction) {
        return false;
    }

    auto it = rgb_info.find(context.rgb_feature_key);
    if (it == rgb_info.end()) {
        it = rgb_info.find("default");
    }
    if (it == rgb_info.end()) {
        return false;
    }

    const double ratio = context.effective_screen_ratio();

    switch (_op) {
        case Op::ALL: {
            for (const auto& info : it->second) {
                if (!BAASImageUtil::judge_rgb_range(
                            image,
                            info.p,
                            info._min,
                            info._max,
                            ratio,
                            check_around,
                            around_range
                    )) {
                    return false;
                }
            }
            output.matched = true;
            return true;
        }
        case Op::ANY: {
            for (const auto& info : it->second) {
                if (BAASImageUtil::judge_rgb_range(
                            image,
                            info.p,
                            info._min,
                            info._max,
                            ratio,
                            check_around,
                            around_range
                    )) {
                    output.matched = true;
                    return true;
                }
            }
            return false;
        }
        case Op::ALL_NOT: {
            for (const auto& info : it->second) {
                if (BAASImageUtil::judge_rgb_range(
                            image,
                            info.p,
                            info._min,
                            info._max,
                            ratio,
                            check_around,
                            around_range
                    )) {
                    return false;
                }
            }
            output.matched = true;
            return true;
        }
        case Op::ANY_NOT: {
            for (const auto& info : it->second) {
                if (!BAASImageUtil::judge_rgb_range(
                            image,
                            info.p,
                            info._min,
                            info._max,
                            ratio,
                            check_around,
                            around_range
                    )) {
                    output.matched = true;
                    return true;
                }
            }
            return false;
        }
    }

    return false;
}

double JudgePointRGBRangeFeature::self_average_cost(const FeatureContext& context) const
{
    auto it = rgb_info.find(context.rgb_feature_key);
    if (it == rgb_info.end()) {
        it = rgb_info.find("default");
    }
    return it == rgb_info.end() ? 0.0 : static_cast<double>(it->second.size() * 8);
}

void JudgePointRGBRangeFeature::show() const
{
    if (!kLog.should_log(BAASLogLevel::DEBUG)) {
        return;
    }
    _display_basic_info();
    BAAS_LOG_DEBUG(kLog, "feature.rgb_range.show", "op", static_cast<int>(_op), "profiles", rgb_info.size());
    for (const auto& [key, vec] : rgb_info) {
        for (const auto& info : vec) {
            BAAS_LOG_DEBUG(
                    kLog,
                    "feature.rgb_range.point",
                    "profile",
                    key,
                    "position",
                    info.get_position(),
                    "rgb_range",
                    info.get_rgb_range()
            );
        }
    }
}

void JudgePointRGBRangeFeature::_decode_single_rgb_info(
        const nlohmann::json& j,
        std::vector<RGBInfo>& out
)
{
    if (!j.is_object()) {
        throw JudgePointRGBRangeFeatureError("Single rgb_info should be object position type.");
    }
    if (!j.contains("positions") || !j.contains("range")) {
        throw JudgePointRGBRangeFeatureError("'positions' and 'range' should be in rgb_info");
    }
    if (!j["positions"].is_array() || !j["range"].is_array()) {
        throw JudgePointRGBRangeFeatureError("'positions' and 'range' should be array");
    }
    if (j["positions"].size() != j["range"].size()) {
        throw JudgePointRGBRangeFeatureError("'positions' and 'range' length not match");
    }

    out.clear();
    const std::size_t size = j["positions"].size();
    out.resize(size);
    std::size_t count = 0;
    for (const auto& pos : j["positions"]) {
        if (!pos.is_array() || pos.size() != 2) {
            throw JudgePointRGBRangeFeatureError("single position length should be 2");
        }
        out[count].p.x = pos[0].get<int>();
        out[count].p.y = pos[1].get<int>();
        ++count;
    }

    count = 0;
    for (const auto& rng : j["range"]) {
        if (!rng.is_array() || rng.size() != 6) {
            throw JudgePointRGBRangeFeatureError("single range length should be 6");
        }
        out[count]._min[0] = rng[0].get<std::uint8_t>();
        out[count]._max[0] = rng[1].get<std::uint8_t>();
        out[count]._min[1] = rng[2].get<std::uint8_t>();
        out[count]._max[1] = rng[3].get<std::uint8_t>();
        out[count]._min[2] = rng[4].get<std::uint8_t>();
        out[count]._max[2] = rng[5].get<std::uint8_t>();
        ++count;
    }
}

BAAS_NAMESPACE_END
