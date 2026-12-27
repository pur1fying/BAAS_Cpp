#ifndef BAAS_CPP_FEATURE_FEATURECACHE_H_
#define BAAS_CPP_FEATURE_FEATURECACHE_H_

#include <map>
#include <mutex>
#include <optional>
#include <string>

#include <opencv2/core.hpp>

#include "feature/FeatureContext.h"

BAAS_NAMESPACE_BEGIN

class BaseFeature;

class FeatureCache {
public:
    struct FeatureState {
        std::optional<bool> round_feature_appear_state;
        double feature_average_cost = 0.0;

        void reset() noexcept
        {
            round_feature_appear_state.reset();
        }
    };

    FeatureCache() = default;

    explicit FeatureCache(const FeatureContext& initial_context);

    void init(const FeatureContext& initial_context);

    void set_frame(const ScreenshotFrame& frame);

    void set_frame_and_reset(const ScreenshotFrame& frame);

    [[nodiscard]] ScreenshotFrame frame() const;

    void set_screenshot(const cv::Mat& screenshot);

    [[nodiscard]] cv::Mat screenshot_clone() const;

    [[nodiscard]] FeatureContext context(bool show_log) const;

    void reset_feature(const std::string& name);

    void reset_all();

    bool appear(
            const std::string& feature_name,
            FeatureMatchResult& output,
            bool show_log = false
    );

    bool appear(const std::string& feature_name);

    [[nodiscard]] std::recursive_mutex& mutex() const noexcept
    {
        return mutex_;
    }

private:
    FeatureState& ensure_state_unlocked(
            const std::string& name,
            const BaseFeature* known_feature = nullptr
    );

    mutable std::recursive_mutex mutex_;
    FeatureContext context_;
    std::map<std::string, FeatureState> feature_state_map_;
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_FEATURE_FEATURECACHE_H_
