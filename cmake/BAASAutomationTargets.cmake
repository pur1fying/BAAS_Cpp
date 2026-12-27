include_guard(GLOBAL)

# Layer 2: Stateless image/RGB feature recognition & per-session FeatureCache (zero BAAS.h).
add_library(
        BAAS_feature
        STATIC
        "${BAAS_PROJECT_PATH}/src/feature/BAASFeature.cpp"
        "${BAAS_PROJECT_PATH}/src/feature/BaseFeature.cpp"
        "${BAAS_PROJECT_PATH}/src/feature/FeatureCache.cpp"
        "${BAAS_PROJECT_PATH}/src/feature/FilterRGBMatchTemplateFeature.cpp"
        "${BAAS_PROJECT_PATH}/src/feature/JudgePointRGBRangeFeature.cpp"
        "${BAAS_PROJECT_PATH}/src/feature/MatchTemplateFeature.cpp"
)
add_library(BAAS::Feature ALIAS BAAS_feature)
_baas_apply_strict_compile_options(BAAS_feature)
target_link_libraries(
        BAAS_feature
        PUBLIC
        BAAS::ConfigAndResource
)

# Layer 2: Stateless UI procedures & ProcedureContext contract (zero BAAS.h).
add_library(
        BAAS_procedure
        STATIC
        "${BAAS_PROJECT_PATH}/src/procedure/BAASProcedure.cpp"
        "${BAAS_PROJECT_PATH}/src/procedure/BaseProcedure.cpp"
        "${BAAS_PROJECT_PATH}/src/procedure/AppearThenClickProcedure.cpp"
)
add_library(BAAS::Procedure ALIAS BAAS_procedure)
_baas_apply_strict_compile_options(BAAS_procedure)
target_link_libraries(
        BAAS_procedure
        PUBLIC
        BAAS::Feature
)

# Layer 2: RAII device connection, screenshot, and control backends (zero BAAS.h).
set(
        BAAS_DEVICE_SOURCES
        "${BAAS_PROJECT_PATH}/src/device/BAASAdbUtils.cpp"
        "${BAAS_PROJECT_PATH}/src/device/BAASConnection.cpp"
        "${BAAS_PROJECT_PATH}/src/device/BAASConnectionAttr.cpp"
        "${BAAS_PROJECT_PATH}/src/device/BAASLdopengl.cpp"
        "${BAAS_PROJECT_PATH}/src/device/BAASNemu.cpp"
        "${BAAS_PROJECT_PATH}/src/device/NemuPixelConvert.cpp"
        "${BAAS_PROJECT_PATH}/src/device/control/AdbControl.cpp"
        "${BAAS_PROJECT_PATH}/src/device/control/BAASControl.cpp"
        "${BAAS_PROJECT_PATH}/src/device/control/BaseControl.cpp"
        "${BAAS_PROJECT_PATH}/src/device/control/NemuControl.cpp"
        "${BAAS_PROJECT_PATH}/src/device/screenshot/AdbScreenshot.cpp"
        "${BAAS_PROJECT_PATH}/src/device/screenshot/BAASPacedFrameStream.cpp"
        "${BAAS_PROJECT_PATH}/src/device/screenshot/BAASScreenshot.cpp"
        "${BAAS_PROJECT_PATH}/src/device/screenshot/BaseScreenshot.cpp"
        "${BAAS_PROJECT_PATH}/src/device/screenshot/LDOpenGLScreenshot.cpp"
        "${BAAS_PROJECT_PATH}/src/device/screenshot/NemuScreenshot.cpp"
        "${BAAS_PROJECT_PATH}/src/device/utils.cpp"
)

if(TARGET BAAS::FFmpeg)
    list(
            APPEND
            BAAS_DEVICE_SOURCES
            "${BAAS_PROJECT_PATH}/src/device/BAASScrcpyClient.cpp"
            "${BAAS_PROJECT_PATH}/src/device/control/ScrcpyControl.cpp"
            "${BAAS_PROJECT_PATH}/src/device/screenshot/ScrcpyScreenshot.cpp"
    )
endif()

set(BAAS_DEVICE_HAS_NEMU_AVX2 OFF)
if(CMAKE_SYSTEM_PROCESSOR MATCHES "AMD64|x86_64|x64|i[3-6]86")
    set(BAAS_DEVICE_HAS_NEMU_AVX2 ON)
    set(BAAS_NEMU_AVX2_SOURCE "${BAAS_PROJECT_PATH}/src/device/NemuPixelConvertAvx2.cpp")
    list(APPEND BAAS_DEVICE_SOURCES "${BAAS_NEMU_AVX2_SOURCE}")
    if(MSVC)
        set_source_files_properties(
                "${BAAS_NEMU_AVX2_SOURCE}"
                PROPERTIES
                COMPILE_OPTIONS "/arch:AVX2"
        )
    else()
        set_source_files_properties(
                "${BAAS_NEMU_AVX2_SOURCE}"
                PROPERTIES
                COMPILE_OPTIONS "-mavx2"
        )
    endif()
endif()

add_library(
        BAAS_device
        STATIC
        ${BAAS_DEVICE_SOURCES}
)
add_library(BAAS::Device ALIAS BAAS_device)
_baas_apply_strict_compile_options(BAAS_device)
if(BAAS_DEVICE_HAS_NEMU_AVX2)
    target_compile_definitions(
            BAAS_device
            PUBLIC
            BAAS_NEMU_HAS_AVX2=1
    )
endif()
target_link_libraries(
        BAAS_device
        PUBLIC
        BAAS::ConfigAndResource
)
if(TARGET BAAS::FFmpeg)
    target_compile_definitions(
            BAAS_device
            PUBLIC
            BAAS_DEVICE_ENABLE_SCRCPY
    )
    target_link_libraries(
            BAAS_device
            PUBLIC
            BAAS::FFmpeg
    )
endif()
if(TARGET_OS_NAME STREQUAL "Windows")
    target_link_libraries(BAAS_device PUBLIC ws2_32)
endif()

# Layer 3: BAAS session host owning Config, Connection, Screenshot, Control, and FeatureCache.
if(TARGET BAAS::OcrEngine)
    add_library(BAAS_local_ocr_backend STATIC "${BAAS_PROJECT_PATH}/src/ocr_server/LocalOcrBackend.cpp")
    add_library(BAAS::LocalOcrBackend ALIAS BAAS_local_ocr_backend)
    _baas_apply_strict_compile_options(BAAS_local_ocr_backend)
    target_link_libraries(BAAS_local_ocr_backend PUBLIC BAAS::OcrEngine)
    add_library(
            BAAS_runtime
            STATIC
            "${BAAS_PROJECT_PATH}/src/BAAS.cpp"
    )
    add_library(BAAS::Runtime ALIAS BAAS_runtime)
    _baas_apply_strict_compile_options(BAAS_runtime)
    target_link_libraries(
            BAAS_runtime
            PUBLIC
            BAAS::Device
            BAAS::Feature
            BAAS::Procedure
            BAAS::LocalOcrBackend
    )
endif()
