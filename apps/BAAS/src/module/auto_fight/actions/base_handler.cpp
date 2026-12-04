#include "module/auto_fight/actions/base_handler.h"

#include <string>
#include <utility>

#include "BAASExceptions.h"

BAAS_NAMESPACE_BEGIN

base_handler::base_handler(BattleActionContext& ctx, std::string desc)
    : ctx(ctx),
      logger(ctx.logger()),
      desc(std::move(desc))
{
}

bool base_handler::execute()
{
    throw RuntimeError("BaseHandler class execute should not be called.");
}

void base_handler::display()
{
    throw RuntimeError("BaseHandler class display should not be called.");
}

BAAS_NAMESPACE_END
