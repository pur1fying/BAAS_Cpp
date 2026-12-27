#ifdef _WIN32

#include "device/control/NemuControl.h"

#include "BAASExceptions.h"
#include "device/utils.h"
#include "log/BAASModuleLogger.h"

BAAS_NAMESPACE_BEGIN

namespace {

const auto kLog = baas_get_logger("device.control.nemu");

} // namespace

NemuControl::NemuControl(BAASConnection* conn)
    : BaseControl(conn)
{
}

void NemuControl::init()
{
    std::lock_guard<std::mutex> lock(control_mtx);
    BAAS_LOG_INFO(kLog, "control.nemu.init");
    nemu_connection = BAASNemu::get_instance(connection);
}

void NemuControl::click(
        int x,
        int y
)
{
    std::lock_guard<std::mutex> lock(control_mtx);
    if (!nemu_connection) {
        throw NemuIpcError("NemuControl is not initialized");
    }
    nemu_connection->click(x, y);
}

void NemuControl::long_click(
        int x,
        int y,
        double duration
)
{
    std::lock_guard<std::mutex> lock(control_mtx);
    if (!nemu_connection) {
        throw NemuIpcError("NemuControl is not initialized");
    }
    nemu_connection->long_click(x, y, duration);
}

void NemuControl::swipe(
        int x1,
        int y1,
        int x2,
        int y2,
        double duration
)
{
    std::lock_guard<std::mutex> lock(control_mtx);
    if (!nemu_connection) {
        throw NemuIpcError("NemuControl is not initialized");
    }
    int step_len = 5;
    double sleep_delay = 0.005;
    calc_swipe_params(x1, y1, x2, y2, duration, step_len, sleep_delay);

    nemu_connection->swipe(x1, y1, x2, y2, step_len, sleep_delay);
}

void NemuControl::exit()
{
    std::lock_guard<std::mutex> lock(control_mtx);
    // Release shared ownership; BAASNemu disconnects automatically once all holders drop it.
    nemu_connection.reset();
}

BAAS_NAMESPACE_END

#endif // _WIN32