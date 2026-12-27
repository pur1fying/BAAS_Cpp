#include "device/control/AdbControl.h"

#include <cmath>
#include <limits>
#include <string>

#include "BAASExceptions.h"
#include "log/BAASModuleLogger.h"

BAAS_NAMESPACE_BEGIN

namespace {

const auto kLog = baas_get_logger("device.control.adb");

} // namespace

AdbControl::AdbControl(BAASConnection* conn)
    : BaseControl(conn)
{
}

void AdbControl::init()
{
    std::lock_guard<std::mutex> lock(control_mtx);
    if (connection == nullptr) {
        throw ValueError("AdbControl has null BAASConnection.");
    }
    BAAS_LOG_INFO(kLog, "control.adb.init");
    const std::string res = connection->adb_shell_bytes("echo 000");
    if (res != "000") {
        throw ConnectionError("ADB control probe failed: expected '000', got '" + res + "'.");
    }
}

void AdbControl::click(
        int x,
        int y
)
{
    if (x < 0 || y < 0) {
        throw ValueError("AdbControl click coordinates must be non-negative.");
    }
    std::lock_guard<std::mutex> lock(control_mtx);
    if (connection == nullptr) {
        throw ValueError("AdbControl has null BAASConnection.");
    }
    connection->adb_shell_bytes("input tap " + std::to_string(x) + " " + std::to_string(y));
}

void AdbControl::swipe(
        int x1,
        int y1,
        int x2,
        int y2,
        double duration
)
{
    if (x1 < 0 || y1 < 0 || x2 < 0 || y2 < 0) {
        throw ValueError("AdbControl swipe coordinates must be non-negative.");
    }
    if (!std::isfinite(duration) || duration < 0.0) {
        throw ValueError("AdbControl swipe duration must be finite and >= 0.");
    }
    const double duration_ms = duration * 1000.0;
    const double max_ms = static_cast<double>((std::numeric_limits<int>::max)());
    if (!std::isfinite(duration_ms) || duration_ms > max_ms) {
        throw ValueError("AdbControl swipe duration overflows millisecond range.");
    }
    std::lock_guard<std::mutex> lock(control_mtx);
    if (connection == nullptr) {
        throw ValueError("AdbControl has null BAASConnection.");
    }
    const int duration_int = static_cast<int>(duration_ms);
    connection->adb_shell_bytes(
            "input swipe " + std::to_string(x1) + " " + std::to_string(y1) + " " +
            std::to_string(x2) + " " + std::to_string(y2) + " " + std::to_string(duration_int)
    );
}

void AdbControl::exit()
{
}

void AdbControl::long_click(
        int x,
        int y,
        double duration
)
{
    BAAS_LOG_DEBUG(kLog, "control.adb.long_click_via_swipe", "x", x, "y", y, "duration_sec", duration);
    swipe(x, y, x, y, duration);
}

BAAS_NAMESPACE_END
