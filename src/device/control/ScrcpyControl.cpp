#include "device/control/ScrcpyControl.h"

#include <chrono>
#include <cmath>
#include <limits>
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
        if (!client->start()) {
            throw ScrcpyError("Failed to start Scrcpy client for control.");
        }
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
    if (!std::isfinite(duration) || duration < 0.0) {
        throw ValueError("ScrcpyControl swipe duration must be finite and >= 0.");
    }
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
    if (!std::isfinite(duration) || duration < 0.0) {
        throw ValueError("ScrcpyControl long_click duration must be finite and >= 0.");
    }
    const double duration_ms = duration * 1000.0;
    const double max_ms = static_cast<double>((std::numeric_limits<int>::max)());
    if (!std::isfinite(duration_ms) || duration_ms > max_ms) {
        throw ValueError("ScrcpyControl long_click duration overflows millisecond range.");
    }
    std::lock_guard<std::mutex> lock(control_mtx);
    if (!client) {
        throw ScrcpyError("ScrcpyControl has no client instance.");
    }
    client->touch(x, y);
    const int hold_ms = static_cast<int>(duration_ms);
    if (hold_ms > 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(hold_ms));
    }
    client->touch(x, y, ScrcpyConst::ACTION_UP);
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
}

BAAS_NAMESPACE_END

