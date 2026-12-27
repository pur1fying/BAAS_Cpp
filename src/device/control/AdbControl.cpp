//
// Created by pc on 2024/7/27.
//

#include "device/control/AdbControl.h"

#include "log/BAASModuleLogger.h"

using namespace std;

BAAS_NAMESPACE_BEGIN

namespace {

const auto kLog = baas_get_logger("device.control.adb");

} // namespace

AdbControl::AdbControl(BAASConnection* connection) : BaseControl(connection)
{

}

void AdbControl::init()
{
    BAAS_LOG_INFO(kLog, "control.adb.init");
    string res = connection->adb_shell_bytes("echo 000");
    assert(res == "000");
}

void AdbControl::click(
        int x,
        int y
)
{
    connection->adb_shell_bytes("input tap " + to_string(x) + " " + to_string(y));
}

void AdbControl::swipe(
        int x1,
        int y1,
        int x2,
        int y2,
        double duration
)
{
    int duration_int = (int) (duration * 1000);
    connection->adb_shell_bytes(
            "input swipe " + to_string(x1) + " " + to_string(y1) + " " + to_string(x2) + " " + to_string(y2) + " " +
            to_string(duration_int));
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
