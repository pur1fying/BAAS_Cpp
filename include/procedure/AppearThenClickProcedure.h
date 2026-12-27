#ifndef BAAS_CPP_PROCEDURE_APPEARTHENCLICKPROCEDURE_H_
#define BAAS_CPP_PROCEDURE_APPEARTHENCLICKPROCEDURE_H_

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "procedure/BaseProcedure.h"

#define BAAS_PROCEDURE_TYPE_APPEAR_THEN_CLICK 0

BAAS_NAMESPACE_BEGIN

struct _click_param {
    std::string description;
    int x = 0;
    int y = 0;
    long long interval = 0;
    double pre_wait = 0.0;
    double post_wait = 0.0;
    int count = 1;
    double click_interval = 0.0;
    std::uint8_t type = 1;
    int offset = 5;
};

class AppearThenClickProcedure : public BaseProcedure {
public:
    explicit AppearThenClickProcedure(std::unique_ptr<BAASConfig> possible_features);

    void implement(
            ProcedureContext& context,
            ProcedureResult& result,
            const ProcedurePatch* patch = nullptr,
            bool skip_first_screenshot = false
    ) const override;

    [[nodiscard]] std::vector<std::string> referenced_features() const override;

private:
    static _click_param _get_click_param(const BAASConfig& parameters);

    std::vector<_click_param> possibles;
    std::vector<std::string> possibles_feature_names;
    std::vector<std::string> end_feature_names;
    long long max_stuck_time = 20000;
    long long max_execute_time = 6000000;
    int max_click = 20;
    bool enable_tentative_click = false;
    int tentative_click_x = 640;
    int tentative_click_y = 360;
    long long tentative_click_stuck_time = 10000;
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_PROCEDURE_APPEARTHENCLICKPROCEDURE_H_
