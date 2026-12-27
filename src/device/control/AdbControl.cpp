#include "device/control/AdbControl.h"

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
    std::lock_guard<std::mutex> lock(control_mtx);
    if (connection == nullptr) {
        throw ValueError("AdbControl has null BAASConnection.");
    }
    const int duration_int = static_cast<int>(duration * 1000.0);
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
