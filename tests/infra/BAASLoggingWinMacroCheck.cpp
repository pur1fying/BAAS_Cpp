// Deliberately include <windows.h> WITHOUT NOMINMAX (or define min/max/ERROR macros)
// before Wave 1A public headers to guarantee compile-time immunity to Win32 macro pollution.
#ifdef _WIN32
#include <windows.h>
#else
#ifndef ERROR
#define ERROR 0
#endif
#ifndef min
#define min(a, b) (((a) < (b)) ? (a) : (b))
#endif
#ifndef max
#define max(a, b) (((a) > (b)) ? (a) : (b))
#endif
#endif

#include "RuntimePaths.h"
#include "log/BAASLogSystem.h"
#include "log/BAASLogTypes.h"
#include "log/BAASModuleLogger.h"
#include "utils/BAASStringUtil.h"
#include "utils/BAASSystemUtil.h"
#include "utils/BAASTextUtil.h"

namespace baas_test {

void verify_win32_macro_pollution_immunity()
{
    const auto log = baas::baas_get_logger("macro.win32.check");
    BAAS_LOG_ERROR(log, "macro.error.check", "code", 1);
    BAAS_LOG_THROTTLED(log, 1000, ERROR, "macro.throttled.error.check", "code", 2);
}

} // namespace baas_test
