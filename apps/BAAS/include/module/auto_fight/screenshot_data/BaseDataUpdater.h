#ifndef BAAS_CPP_MODULE_AUTO_FIGHT_SCREENSHOT_DATA_BASEDATAUPDATER_H_
#define BAAS_CPP_MODULE_AUTO_FIGHT_SCREENSHOT_DATA_BASEDATAUPDATER_H_

#include <string>

#include "BAASLogger.h"
#include "feature/FeatureContext.h"
#include "module/auto_fight/auto_fight_d.h"

BAAS_NAMESPACE_BEGIN

class BaseDataUpdater {
public:
    explicit BaseDataUpdater(BAASLogger* logger);

    virtual ~BaseDataUpdater() = default;

    static bool at_fight_page(const FeatureContext& ctx);

    virtual UpdaterResult update(const UpdaterRoundRequest& req);

    virtual double estimated_time_cost(const UpdaterScheduleFlags& flags) const;

    virtual std::string data_name() const;

    virtual void display_data(const BattleSnapshot& snapshot) const;

protected:
    BAASLogger* logger = nullptr;
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_MODULE_AUTO_FIGHT_SCREENSHOT_DATA_BASEDATAUPDATER_H_
