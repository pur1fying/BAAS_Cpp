#ifndef BAAS_CPP_PROCEDURE_BASEPROCEDURE_H_
#define BAAS_CPP_PROCEDURE_BASEPROCEDURE_H_

#include <memory>
#include <string>
#include <vector>

#include "config/BAASConfig.h"
#include "procedure/ProcedureContext.h"

#define BAAS_ACTION_TYPE_DO_NOTHING 0
#define BAAS_ACTION_TYPE_CLICK 1
#define BAAS_ACTION_TYPE_LONG_CLICK 2
#define BAAS_ACTION_TYPE_SWIPE 3

BAAS_NAMESPACE_BEGIN

class BaseProcedure {
public:
    explicit BaseProcedure(std::unique_ptr<BAASConfig> possible_feature);

    virtual ~BaseProcedure() = default;

    virtual void implement(
            ProcedureContext& context,
            ProcedureResult& result,
            const ProcedurePatch* patch = nullptr,
            bool skip_first_screenshot = false
    ) const;

    [[nodiscard]] virtual std::vector<std::string> referenced_features() const;

    [[nodiscard]] inline const BAASConfig& get_config() const
    {
        return *possible_feature;
    }

    inline void set_name(const std::string& procedure_name)
    {
        name = procedure_name;
    }

    [[nodiscard]] inline const std::string& get_name() const noexcept
    {
        return name;
    }

protected:
    std::unique_ptr<BAASConfig> possible_feature;
    std::string name;
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_PROCEDURE_BASEPROCEDURE_H_
