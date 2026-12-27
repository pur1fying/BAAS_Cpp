#ifndef BAAS_CPP_MODULE_AUTO_FIGHT_SCREENSHOT_DATA_BASEDATAUPDATER_H_
#define BAAS_CPP_MODULE_AUTO_FIGHT_SCREENSHOT_DATA_BASEDATAUPDATER_H_

#include <cstddef>
#include <cstdint>
#include <string>

#include "feature/FeatureCache.h"
#include "feature/FeatureContext.h"
#include "module/auto_fight/auto_fight_d.h"

BAAS_NAMESPACE_BEGIN

class PersistentFeatureCache {
public:
    class ScopedFrame {
    public:
        ScopedFrame(PersistentFeatureCache& owner, const FeatureContext& ctx);
        ~ScopedFrame() = default;

        ScopedFrame(const ScopedFrame&) = delete;
        ScopedFrame& operator=(const ScopedFrame&) = delete;

        bool appear(const std::string& feature_name);

    private:
        struct FrameReleaseGuard {
            FeatureCache& cache;

            ~FrameReleaseGuard() noexcept;
        };

        FrameReleaseGuard guard_;
    };

    [[nodiscard]] std::size_t init_count() const noexcept
    {
        return init_count_;
    }

private:
    void prepare_for_frame(const FeatureContext& ctx);

    FeatureCache cache_;
    bool initialized_ = false;
    std::uint64_t feature_generation_ = 0;
    std::string image_resource_prefix_;
    std::string rgb_feature_key_;
    double screen_ratio_ = 0.0;
    bool show_log_ = false;
    std::size_t init_count_ = 0;
};

class BaseDataUpdater {
public:
    BaseDataUpdater() = default;

    virtual ~BaseDataUpdater() = default;

    static bool at_fight_page(const FeatureContext& ctx);

    [[nodiscard]] static std::size_t at_fight_page_cache_init_count() noexcept;

    virtual UpdaterResult update(const UpdaterRoundRequest& req);

    virtual double estimated_time_cost(const UpdaterScheduleFlags& flags) const;

    virtual std::string data_name() const;

    virtual void display_data(const BattleSnapshot& snapshot) const;
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_MODULE_AUTO_FIGHT_SCREENSHOT_DATA_BASEDATAUPDATER_H_
