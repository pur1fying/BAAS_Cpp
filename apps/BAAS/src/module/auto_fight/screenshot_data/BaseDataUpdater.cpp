#include "module/auto_fight/screenshot_data/BaseDataUpdater.h"

#include <cstddef>
#include <cstdint>
#include <string>

#include "BAASExceptions.h"
#include "feature/BAASFeature.h"

BAAS_NAMESPACE_BEGIN

namespace {

PersistentFeatureCache& thread_fight_page_cache()
{
    thread_local PersistentFeatureCache instance;
    return instance;
}

} // namespace

PersistentFeatureCache::ScopedFrame::FrameReleaseGuard::~FrameReleaseGuard() noexcept
{
    try {
        cache.set_frame(ScreenshotFrame{});
    } catch (...) {
    }
}

PersistentFeatureCache::ScopedFrame::ScopedFrame(
        PersistentFeatureCache& owner,
        const FeatureContext& ctx
)
    : guard_{owner.cache_}
{
    owner.prepare_for_frame(ctx);
}

bool PersistentFeatureCache::ScopedFrame::appear(const std::string& feature_name)
{
    return guard_.cache.appear(feature_name);
}

void PersistentFeatureCache::prepare_for_frame(const FeatureContext& ctx)
{
    const std::uint64_t current_gen = BAASFeature::generation();
    const bool needs_init =
            !initialized_ ||
            feature_generation_ != current_gen ||
            image_resource_prefix_ != ctx.image_resource_prefix ||
            rgb_feature_key_ != ctx.rgb_feature_key ||
            screen_ratio_ != ctx.screen_ratio ||
            show_log_ != ctx.show_log;
    if (needs_init) {
        cache_.init(ctx);
        feature_generation_ = current_gen;
        image_resource_prefix_ = ctx.image_resource_prefix;
        rgb_feature_key_ = ctx.rgb_feature_key;
        screen_ratio_ = ctx.screen_ratio;
        show_log_ = ctx.show_log;
        initialized_ = true;
        ++init_count_;
    } else {
        cache_.set_frame_and_reset(ctx.frame);
    }
}

bool BaseDataUpdater::at_fight_page(const FeatureContext& ctx)
{
    if (ctx.frame.empty()) {
        return false;
    }
    PersistentFeatureCache::ScopedFrame scoped(thread_fight_page_cache(), ctx);
    return scoped.appear("fight_pause-button_appear");
}

std::size_t BaseDataUpdater::at_fight_page_cache_init_count() noexcept
{
    return thread_fight_page_cache().init_count();
}

UpdaterResult BaseDataUpdater::update(const UpdaterRoundRequest&)
{
    throw RuntimeError("BaseDataUpdater::update should not be called directly.");
}

double BaseDataUpdater::estimated_time_cost(const UpdaterScheduleFlags&) const
{
    throw RuntimeError("BaseDataUpdater::estimated_time_cost should not be called directly.");
}

std::string BaseDataUpdater::data_name() const
{
    return "BaseData";
}

void BaseDataUpdater::display_data(const BattleSnapshot&) const
{
    throw RuntimeError("BaseDataUpdater::display_data should not be called directly.");
}

BAAS_NAMESPACE_END
