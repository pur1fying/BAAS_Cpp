#include "device/control/BaseControl.h"

#include "BAASExceptions.h"
#include "BAASGlobals.h"

BAAS_NAMESPACE_BEGIN

BaseControl::BaseControl(BAASConnection* conn)
    : connection(conn),
      logger(conn != nullptr ? conn->get_logger() : BAASGlobalLogger)
{
}

void BaseControl::init()
{
    throw RuntimeError("Base control class init function should not be called.");
}

void BaseControl::click(
        int x,
        int y
)
{
    (void)x;
    (void)y;
    throw RuntimeError("Base control class click function should not be called.");
}

void BaseControl::long_click(
        int x,
        int y,
        double duration
)
{
    (void)x;
    (void)y;
    (void)duration;
    throw RuntimeError("Base control class long_click function should not be called.");
}

void BaseControl::swipe(
        int x1,
        int y1,
        int x2,
        int y2,
        double duration
)
{
    (void)x1;
    (void)y1;
    (void)x2;
    (void)y2;
    (void)duration;
    throw RuntimeError("Base control class swipe function should not be called.");
}

void BaseControl::exit()
{
    throw RuntimeError("Base control class exit function should not be called.");
}

BAAS_NAMESPACE_END
