#ifndef BAAS_CPP_ANDROID_EXPORTS_H_
#define BAAS_CPP_ANDROID_EXPORTS_H_

#include "BAASExport.h"

#ifdef __cplusplus
extern "C" {
#endif

BAAS_API void start_server(const char* res_dir);
BAAS_API void stop_server();

#ifdef __cplusplus
}
#endif

#endif // BAAS_CPP_ANDROID_EXPORTS_H_
