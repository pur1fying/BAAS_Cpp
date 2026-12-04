#ifndef BAAS_CPP_PROCEDURE_PROCEDURECONTEXT_H_
#define BAAS_CPP_PROCEDURE_PROCEDURECONTEXT_H_

#include <cstdint>
#include <optional>
#include <string>

#include "BAASLogger.h"
#include "BAASTypes.h"
#include "feature/FeatureContext.h"
#include "utils/BAASChronoUtil.h"

BAAS_NAMESPACE_BEGIN

struct ProcedureResult {
    std::string matched_end_feature;

    void clear() noexcept
    {
        matched_end_feature.clear();
    }
};

struct TentativeClickPatch {
    bool enable = false;
    int x = 0;
    int y = 0;
    double interval_sec = 0.0;
};

struct ProcedurePatch {
    std::optional<double> max_execute_time_sec;
    std::optional<TentativeClickPatch> tentative_click;
    std::optional<BAASPoint> override_first_possible_point;
};

class ProcedureContext {
public:
    virtual ~ProcedureContext() = default;

    [[nodiscard]] virtual bool is_running() const = 0;

    virtual void update_screenshot_and_reset_features() = 0;

    virtual bool feature_appear(
            const std::string& feature_name,
            FeatureMatchResult& result,
            bool show_log
    ) = 0;

    virtual void click(
            int x,
            int y,
            int count,
            std::uint8_t type,
            int offset,
            double click_interval,
            double pre_wait,
            double post_wait,
            const std::string& description
    ) = 0;

    [[nodiscard]] virtual BAASLogger* logger() const noexcept
    {
        return BAASGlobalLogger;
    }

    [[nodiscard]] virtual bool show_compare_log() const noexcept
    {
        return false;
    }

    [[nodiscard]] virtual long long now_ms() const
    {
        return BAASChronoUtil::getCurrentTimeMS();
    }
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_PROCEDURE_PROCEDURECONTEXT_H_
