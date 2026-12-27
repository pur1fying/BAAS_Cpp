#ifndef BAAS_CPP_APPS_BAAS_UTILS_H_
#define BAAS_CPP_APPS_BAAS_UTILS_H_

#include <filesystem>

#include "config/BAASOcrRuntimeSettings.h"
#include "core_defines.h"

BAAS_NAMESPACE_BEGIN

extern std::filesystem::path BAAS_AUTO_FIGHT_WORKFLOW_DIR;

extern std::filesystem::path BAAS_YOLO_MODEL_DIR;

void init_globals(
        const std::filesystem::path& project_dir = {},
        bool local_ocr = true,
        const BAASOcrRuntimeSettings* ocr_settings = nullptr
);

void reset_globals() noexcept;

BAAS_NAMESPACE_END

#endif // BAAS_CPP_APPS_BAAS_UTILS_H_
