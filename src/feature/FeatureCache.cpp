#include "feature/FeatureCache.h"

#include <algorithm>
#include <cstddef>
#include <utility>
#include <vector>

#include "feature/BAASFeature.h"
#include "log/BAASModuleLogger.h"

BAAS_NAMESPACE_BEGIN

namespace {

const auto kLog = baas_get_logger("feature.cache");

} // namespace

FeatureCache::FeatureCache(const FeatureContext& initial_context)
{
    init(initial_context);
}

void FeatureCache::init(const FeatureContext& initial_context)
{
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    context_ = initial_context;
    feature_state_map_.clear();
    for (const auto& name : BAASFeature::get_feature_list()) {
        feature_state_map_[name] = {
            std::nullopt,
            BAASFeature::get_feature(name).all_average_cost(context_)
        };
    }
}

void FeatureCache::set_frame(const ScreenshotFrame& frame)
{
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    context_.frame = frame;
}

void FeatureCache::set_frame_and_reset(const ScreenshotFrame& frame)
{
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    context_.frame = frame;
    for (auto& [_, state] : feature_state_map_) {
        state.reset();
    }
}

ScreenshotFrame FeatureCache::frame() const
{
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    return context_.frame;
}

void FeatureCache::set_screenshot(const cv::Mat& screenshot)
{
    set_frame(ScreenshotFrame::from_mat(screenshot));
}

cv::Mat FeatureCache::screenshot() const
{
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    return context_.frame.native();
}

cv::Mat FeatureCache::screenshot_clone() const
{
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    return context_.frame.empty() ? cv::Mat() : context_.frame.native().clone();
}

FeatureContext FeatureCache::context(bool show_log) const
{
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    FeatureContext snap = context_;
    snap.show_log = show_log;
    return snap;
}

void FeatureCache::reset_feature(const std::string& name)
{
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    auto found = feature_state_map_.find(name);
    if (found != feature_state_map_.end()) {
        found->second.reset();
    }
}

void FeatureCache::reset_all()
{
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    for (auto& [_, state] : feature_state_map_) {
        state.reset();
    }
}

FeatureCache::FeatureState& FeatureCache::ensure_state_unlocked(const std::string& name)
{
    auto it = feature_state_map_.find(name);
    if (it != feature_state_map_.end()) {
        return it->second;
    }
    auto [inserted, _] = feature_state_map_.emplace(
            name,
            FeatureState{std::nullopt, BAASFeature::get_feature(name).all_average_cost(context_)}
    );
    return inserted->second;
}

bool FeatureCache::appear(
        const std::string& feature_name,
        FeatureMatchResult& output,
        bool show_log
)
{
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (!BAASFeature::contains(feature_name)) {
        if (show_log) {
            BAAS_LOG_ERROR(kLog, "feature.not_found", "name", feature_name);
        }
        return false;
    }

    FeatureState& state = ensure_state_unlocked(feature_name);
    if (state.round_feature_appear_state.has_value()) {
        if (show_log) {
            BAAS_LOG_DEBUG(
                    kLog,
                    "feature.cache_hit",
                    "name",
                    feature_name,
                    "result",
                    *state.round_feature_appear_state
            );
        }
        return *state.round_feature_appear_state;
    }

    const BaseFeature& feature = BAASFeature::get_feature(feature_name);
    const bool has_self = feature.get_feature_type() != -1;
    const bool has_and = feature.has_and_feature();
    const bool has_or = feature.has_or_feature();

    FeatureContext eval_ctx = context_;
    eval_ctx.show_log = show_log;

    bool self_result = false;
    if (has_self) {
        try {
            self_result = feature.appear(eval_ctx, output);
        } catch (const nlohmann::json::exception& error) {
            BAAS_LOG_ERROR(kLog, "feature.compare_error", "name", feature_name, "error", error.what());
            throw BAASFeatureError(
                    "Feature [ " + feature_name + " ] compare error : " + std::string(error.what())
            );
        }
        if (show_log && !output.log.empty() && kLog.should_log(BAASLogLevel::DEBUG)) {
            for (const auto& entry : output.log) {
                BAAS_LOG_DEBUG(kLog, "feature.compare_detail", "name", feature_name, "detail", entry);
            }
        }
        if (feature.is_primitive() ||
            (self_result && has_or && !has_and) ||
            (!self_result && has_and && !has_or)) {
            state.round_feature_appear_state = self_result;
            return self_result;
        }
    }

    // Equal costs preserve OR-before-AND and each configured list's order.
    std::vector<std::pair<std::string, bool>> feature_queue;
    feature_queue.reserve(feature.get_or_features().size() + feature.get_and_features().size());
    for (const auto& child_name : feature.get_or_features()) {
        feature_queue.emplace_back(child_name, true);
    }
    for (const auto& child_name : feature.get_and_features()) {
        feature_queue.emplace_back(child_name, false);
    }
    std::stable_sort(
            feature_queue.begin(),
            feature_queue.end(),
            [&](const auto& left, const auto& right) {
                return ensure_state_unlocked(left.first).feature_average_cost <
                       ensure_state_unlocked(right.first).feature_average_cost;
            }
    );

    std::size_t remaining_and = feature.get_and_features().size();
    for (const auto& [child_name, is_or] : feature_queue) {
        FeatureMatchResult child_output;
        const bool child_result = appear(child_name, child_output, show_log);
        if (is_or && child_result) {
            state.round_feature_appear_state = true;
            return true;
        }
        if (!is_or) {
            if (!child_result) {
                state.round_feature_appear_state = false;
                return false;
            }
            --remaining_and;
            if (!has_self && remaining_and == 0) {
                state.round_feature_appear_state = true;
                return true;
            }
        }
    }

    const bool final_result = has_self ? self_result : has_and;
    state.round_feature_appear_state = final_result;
    return final_result;
}

bool FeatureCache::appear(const std::string& feature_name)
{
    FeatureMatchResult output;
    const bool show_log = [&]() {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        return context_.show_log;
    }();
    return appear(feature_name, output, show_log);
}

BAAS_NAMESPACE_END
