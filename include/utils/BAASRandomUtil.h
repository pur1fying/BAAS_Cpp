#ifndef BAAS_CPP_UTILS_BAASRANDOMUTIL_H_
#define BAAS_CPP_UTILS_BAASRANDOMUTIL_H_

#include "core_defines.h"

BAAS_NAMESPACE_BEGIN

class BAASRandomUtil {
public:
    static double genRandDouble(
            const double& min,
            const double& max
    );

    static int genRandInt(
            const int& min,
            const int& max
    );
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_UTILS_BAASRANDOMUTIL_H_
