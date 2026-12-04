#include "module/auto_fight/screenshot_data/BaseDataUpdater.h"

#include <string>

#include "BAASExceptions.h"
#include "feature/BAASFeature.h"

BAAS_NAMESPACE_BEGIN

BaseDataUpdater::BaseDataUpdater(BAASLogger* logger)
    : logger(logger)
{
}

bool BaseDataUpdater::at_fight_page(const FeatureContext& ctx)
{
    FeatureCache local_cache(ctx);
    return local_cache.appear("fight_pause-button_appear");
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
