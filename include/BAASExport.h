#ifndef BAAS_CPP_BAASEXPORT_H_
#define BAAS_CPP_BAASEXPORT_H_

#include "core_defines.h"

#ifdef _WIN32
    #if defined(BAAS_STATIC_DEFINE)
        #define BAAS_API
    #elif defined(BAAS_BUILD_DLL)
        #define BAAS_API __declspec(dllexport)
    #else
        #define BAAS_API __declspec(dllimport)
    #endif
#elif (defined(UNIX_LIKE_PLATFORM) && (UNIX_LIKE_PLATFORM == 1)) || defined(__ANDROID__)
    #define BAAS_API __attribute__((visibility("default")))
#else
    #define BAAS_API
#endif

#endif // BAAS_CPP_BAASEXPORT_H_
