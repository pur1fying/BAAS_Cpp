#include "module/auto_fight/screenshot_data/BaseDataUpdater.h"

#include <cstddef>
#include <cstdint>
#include <string>

#include "BAASExceptions.h"
#include "feature/BAASFeature.h"

BAAS_NAMESPACE_BEGIN

namespace {

struct PersistentFightPageCache {
    FeatureCache cache;
    bool initialized = false;
    std::uint64_t feature_generation = 0;
    std::string image_resource_prefix;
    std::string rgb_feature_key;
    double screen_ratio = 0.0;
    bool show_log = false;
    std::size_t init_count = 0;
};

PersistentFightPageCache& thread_fight_page_cache()
{
    thread_local PersistentFightPageCache instance;
    return instance;
}

struct ScopedFrameRelease {
    FeatureCache& cache;

    ~ScopedFrameRelease() noexcept
    {
        try {
            cache.set_frame(ScreenshotFrame{});
        } catch (...) {
        }
    }
};

} // namespace

bool BaseDataUpdater::at_fight_page(const FeatureContext& ctx)
{
    if (ctx.frame.empty()) {
        return false;
    }

    PersistentFightPageCache& persistent = thread_fight_page_cache();
    const std::uint64_t current_gen = BAASFeature::generation();
    const bool needs_init =
            !persistent.initialized ||
            persistent.feature_generation != current_gen ||
            persistent.image_resource_prefix != ctx.image_resource_prefix ||
            persistent.rgb_feature_key != ctx.rgb_feature_key ||
            persistent.screen_ratio != ctx.screen_ratio ||
            persistent.show_log != ctx.show_log;
    if (needs_init) {
        persistent.cache.init(ctx);
        persistent.feature_generation = current_gen;
        persistent.image_resource_prefix = ctx.image_resource_prefix;
        persistent.rgb_feature_key = ctx.rgb_feature_key;
        persistent.screen_ratio = ctx.screen_ratio;
        persistent.show_log = ctx.show_log;
        persistent.initialized = true;
        ++persistent.init_count;
    } else {
        persistent.cache.set_frame_and_reset(ctx.frame);
    }

    const ScopedFrameRelease release_guard{persistent.cache};
    return persistent.cache.appear("fight_pause-button_appear");
}

bool BaseDataUpdater::at_fight_page(
        FeatureCache& cache,
        const FeatureContext& ctx
)
{
    if (ctx.frame.empty()) {
        return false;
    }
    cache.set_frame_and_reset(ctx.frame);
    return cache.appear("fight_pause-button_appear");
}

std::size_t BaseDataUpdater::at_fight_page_cache_init_count() noexcept
{
    return thread_fight_page_cache().init_count;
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
