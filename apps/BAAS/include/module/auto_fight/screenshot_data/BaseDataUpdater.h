#ifndef BAAS_CPP_MODULE_AUTO_FIGHT_SCREENSHOT_DATA_BASEDATAUPDATER_H_
#define BAAS_CPP_MODULE_AUTO_FIGHT_SCREENSHOT_DATA_BASEDATAUPDATER_H_

#include <cstddef>
#include <string>

#include "feature/FeatureCache.h"
#include "feature/FeatureContext.h"
#include "module/auto_fight/auto_fight_d.h"

BAAS_NAMESPACE_BEGIN

class BaseDataUpdater {
public:
    BaseDataUpdater() = default;

    virtual ~BaseDataUpdater() = default;

    static bool at_fight_page(const FeatureContext& ctx);

    static bool at_fight_page(
            FeatureCache& cache,
            const FeatureContext& ctx
    );

    [[nodiscard]] static std::size_t at_fight_page_cache_init_count() noexcept;

    virtual UpdaterResult update(const UpdaterRoundRequest& req);

    virtual double estimated_time_cost(const UpdaterScheduleFlags& flags) const;

    virtual std::string data_name() const;

    virtual void display_data(const BattleSnapshot& snapshot) const;
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_MODULE_AUTO_FIGHT_SCREENSHOT_DATA_BASEDATAUPDATER_H_
