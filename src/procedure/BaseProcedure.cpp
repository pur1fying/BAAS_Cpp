#include "procedure/BaseProcedure.h"

#include "BAASExceptions.h"

BAAS_NAMESPACE_BEGIN

BaseProcedure::BaseProcedure(std::unique_ptr<BAASConfig> in_possible_feature)
    : possible_feature(std::move(in_possible_feature))
{
}

void BaseProcedure::implement(
        ProcedureContext& context,
        ProcedureResult& result,
        const ProcedurePatch* patch,
        bool skip_first_screenshot
) const
{
    (void)context;
    (void)result;
    (void)patch;
    (void)skip_first_screenshot;
    throw RuntimeError("BaseProcedure::implement() should not be called directly");
}

BAAS_NAMESPACE_END
