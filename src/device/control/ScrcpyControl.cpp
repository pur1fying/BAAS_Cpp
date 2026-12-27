#include "device/control/ScrcpyControl.h"

#include <chrono>
#include <thread>

#include "BAASExceptions.h"
#include "device/utils.h"
#include "log/BAASModuleLogger.h"

BAAS_NAMESPACE_BEGIN

namespace {

const auto kLog = baas_get_logger("device.control.scrcpy");

} // namespace

ScrcpyControl::ScrcpyControl(BAASConnection* conn)
    : BaseControl(conn)
{
    client = BAASScrcpyClient::get_client(conn);
}

void ScrcpyControl::init()
{
    std::lock_guard<std::mutex> lock(control_mtx);
    if (!client) {
        throw ScrcpyError("ScrcpyControl has no client instance.");
    }
    BAAS_LOG_INFO(kLog, "control.scrcpy.init");
    if (client->get_alive()) {
        BAAS_LOG_INFO(kLog, "control.scrcpy.already_running");
    } else {
        BAAS_LOG_INFO(kLog, "control.scrcpy.starting");
        client->start();
    }
}

void ScrcpyControl::click(
        int x,
        int y
)
{
    std::lock_guard<std::mutex> lock(control_mtx);
    if (!client) {
        throw ScrcpyError("ScrcpyControl has no client instance.");
    }
    client->touch(x, y);
    client->touch(x, y, ScrcpyConst::ACTION_UP);
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
}

void ScrcpyControl::swipe(
        int x1,
        int y1,
        int x2,
        int y2,
        double duration
)
{
    std::lock_guard<std::mutex> lock(control_mtx);
    if (!client) {
        throw ScrcpyError("ScrcpyControl has no client instance.");
    }
    int step_len = 5;
    double sleep_delay = 0.005;
    calc_swipe_params(x1, y1, x2, y2, duration, step_len, sleep_delay);

    client->swipe(x1, y1, x2, y2, step_len, sleep_delay);
}

void ScrcpyControl::exit()
{
    std::lock_guard<std::mutex> lock(control_mtx);
    BAASScrcpyClient::try_release_client(client);
}

void ScrcpyControl::long_click(
        int x,
        int y,
        double duration
)
{
    std::lock_guard<std::mutex> lock(control_mtx);
    if (!client) {
        throw ScrcpyError("ScrcpyControl has no client instance.");
    }
    client->touch(x, y);
    if (duration > 0.0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(static_cast<int>(duration * 1000.0)));
    }
    client->touch(x, y, ScrcpyConst::ACTION_UP);
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
}

BAAS_NAMESPACE_END

