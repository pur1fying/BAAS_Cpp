include_guard(GLOBAL)

function(_baas_apply_common_compile_options target_name)
    target_compile_features(${target_name} PUBLIC cxx_std_20)
    if(MSVC)
        target_compile_options(
                ${target_name}
                PRIVATE
                "$<$<C_COMPILER_ID:MSVC>:/utf-8>"
                "$<$<CXX_COMPILER_ID:MSVC>:/utf-8>"
                "$<$<C_COMPILER_ID:MSVC>:/MP>"
                "$<$<CXX_COMPILER_ID:MSVC>:/MP>"
                /W0
        )
    endif()
endfunction()

function(_baas_apply_strict_compile_options target_name)
    target_compile_features(${target_name} PUBLIC cxx_std_20)
    if(MSVC)
        target_compile_options(
                ${target_name}
                PRIVATE
                "$<$<C_COMPILER_ID:MSVC>:/utf-8>"
                "$<$<CXX_COMPILER_ID:MSVC>:/utf-8>"
                "$<$<C_COMPILER_ID:MSVC>:/MP>"
                "$<$<CXX_COMPILER_ID:MSVC>:/MP>"
                /W3
        )
    else()
        target_compile_options(
                ${target_name}
                PRIVATE
                -Wall
                -Wextra
        )
    endif()
endfunction()

if(TARGET BAAS::httplib)
    add_library(BAAS_local_http STATIC "${BAAS_PROJECT_PATH}/src/BAASLocalHttp.cpp")
    add_library(BAAS::LocalHttp ALIAS BAAS_local_http)
    _baas_apply_common_compile_options(BAAS_local_http)
    target_include_directories(BAAS_local_http PUBLIC "${BAAS_PROJECT_PATH}/include")
    target_link_libraries(BAAS_local_http PUBLIC BAAS::httplib)
    if(WIN32)
        target_link_libraries(BAAS_local_http PUBLIC ws2_32)
    endif()
endif()

# Layer 0: Pure data types, exceptions, thread-safe queue & thread pool (zero OpenCV / filesystem).
add_library(
        BAAS_core_types
        STATIC
        "${BAAS_PROJECT_PATH}/src/BAASTypes.cpp"
)
add_library(BAAS::CoreTypes ALIAS BAAS_core_types)
_baas_apply_strict_compile_options(BAAS_core_types)
target_include_directories(
        BAAS_core_types
        PUBLIC
        "${BAAS_PROJECT_PATH}/include"
)
target_link_libraries(
        BAAS_core_types
        PUBLIC
        BAAS::nlohmann_json
)
if(MSVC)
    target_compile_options(BAAS_core_types PUBLIC /utf-8)
endif()

# Layer 1: Shared memory IPC (non-Android platforms).
if(NOT TARGET_OS_NAME STREQUAL "Android")
    add_library(
            BAAS_ipc
            STATIC
            "${BAAS_PROJECT_PATH}/src/BAASExternalIPC.cpp"
    )
    add_library(BAAS::Ipc ALIAS BAAS_ipc)
    _baas_apply_common_compile_options(BAAS_ipc)
    target_compile_definitions(
            BAAS_ipc
            PUBLIC
            BAAS_STATIC_DEFINE
    )
    target_link_libraries(
            BAAS_ipc
            PUBLIC
            BAAS::CoreTypes
    )
    if(TARGET_OS_NAME STREQUAL "Linux")
        target_link_libraries(BAAS_ipc PUBLIC rt)
    endif()
endif()

# Layer 1: UTF/path/hash/string utilities (zero OpenCV, zero logging, zero Winsock, /W3).
add_library(
        BAAS_text_util
        STATIC
        "${BAAS_PROJECT_PATH}/src/utils/BAASTextUtil.cpp"
        "${BAAS_PROJECT_PATH}/src/RuntimePaths.cpp"
        "${BAAS_PROJECT_PATH}/src/utils/BAASStringUtil.cpp"
)
add_library(BAAS::TextUtil ALIAS BAAS_text_util)
_baas_apply_strict_compile_options(BAAS_text_util)
target_link_libraries(
        BAAS_text_util
        PUBLIC
        BAAS::CoreTypes
        PRIVATE
        BAAS::simdutf
)
if(WIN32)
    target_link_libraries(BAAS_text_util PRIVATE bcrypt)
endif()

# Layer 1: Shell-free subprocess execution & Winsock RAII guard (zero OpenCV, zero logging, /W3).
add_library(
        BAAS_process_util
        STATIC
        "${BAAS_PROJECT_PATH}/src/utils/BAASSystemUtil.cpp"
)
add_library(BAAS::ProcessUtil ALIAS BAAS_process_util)
_baas_apply_strict_compile_options(BAAS_process_util)
target_link_libraries(
        BAAS_process_util
        PUBLIC
        BAAS::CoreTypes
        BAAS::TextUtil
)
if(WIN32)
    target_link_libraries(BAAS_process_util PRIVATE ws2_32)
endif()

# Layer 1: Structured async logging engine & sinks (zero OpenCV, /W3, private spdlog).
add_library(
        BAAS_logging
        STATIC
        "${BAAS_PROJECT_PATH}/src/log/BAASLogFormatter.cpp"
        "${BAAS_PROJECT_PATH}/src/log/BAASLogSystem.cpp"
        "${BAAS_PROJECT_PATH}/src/log/BAASLogSinks.cpp"
)
add_library(BAAS::Logging ALIAS BAAS_logging)
_baas_apply_strict_compile_options(BAAS_logging)
if(MSVC)
    target_compile_options(
            BAAS_logging
            PUBLIC
            "$<$<CXX_COMPILER_ID:MSVC>:/Zc:preprocessor>"
    )
endif()
if(WIN32)
    target_compile_definitions(BAAS_logging PRIVATE SPDLOG_WCHAR_FILENAMES)
endif()
target_link_libraries(
        BAAS_logging
        PUBLIC
        BAAS::CoreTypes
        BAAS::TextUtil
        PRIVATE
        BAAS::spdlog
)
if(TARGET_OS_NAME STREQUAL "Android")
    target_link_libraries(BAAS_logging PRIVATE log)
endif()

# Layer 1: Pure read-only OCR runtime settings loader (zero OpenCV, /W3).
add_library(
        BAAS_ocr_runtime_settings
        STATIC
        "${BAAS_PROJECT_PATH}/src/config/BAASOcrRuntimeSettings.cpp"
)
add_library(BAAS::OcrRuntimeSettings ALIAS BAAS_ocr_runtime_settings)
_baas_apply_strict_compile_options(BAAS_ocr_runtime_settings)
target_include_directories(
        BAAS_ocr_runtime_settings
        PUBLIC
        "${BAAS_PROJECT_PATH}/include"
)
target_link_libraries(
        BAAS_ocr_runtime_settings
        PUBLIC
        BAAS::CoreTypes
        BAAS::TextUtil
        PRIVATE
        BAAS::Logging
)

# Layer 1 (Wave 1A transitional): Remaining legacy non-OpenCV utilities.
add_library(
        BAAS_legacy_util
        STATIC
        "${BAAS_PROJECT_PATH}/src/BAASGlobals.cpp"
        "${BAAS_PROJECT_PATH}/src/utils/BAASChronoUtil.cpp"
        "${BAAS_PROJECT_PATH}/src/utils/BAASNpyIO.cpp"
        "${BAAS_PROJECT_PATH}/src/utils/BAASRandomUtil.cpp"
        "${BAAS_PROJECT_PATH}/src/utils/BAASWaitTimer.cpp"
)
set_property(SOURCE "${BAAS_PROJECT_PATH}/src/BAASGlobals.cpp"
        APPEND PROPERTY OBJECT_DEPENDS "${CMAKE_BINARY_DIR}/BAAS_version.h")
_baas_apply_common_compile_options(BAAS_legacy_util)
target_include_directories(
        BAAS_legacy_util
        PRIVATE
        "${CMAKE_BINARY_DIR}"
)
target_link_libraries(
        BAAS_legacy_util
        PUBLIC
        BAAS::CoreTypes
        BAAS::TextUtil
        PRIVATE
        BAAS::Logging
)

# Layer 1: OpenCV image utilities, ScreenshotFrame, and NMS.
add_library(
        BAAS_image_util
        STATIC
        "${BAAS_PROJECT_PATH}/src/ScreenshotFrame.cpp"
        "${BAAS_PROJECT_PATH}/src/utils/BAASImageNms.cpp"
        "${BAAS_PROJECT_PATH}/src/utils/BAASImageUtil.cpp"
)
add_library(BAAS::ImageUtil ALIAS BAAS_image_util)
_baas_apply_strict_compile_options(BAAS_image_util)
target_link_libraries(
        BAAS_image_util
        PUBLIC
        BAAS::CoreTypes
        BAAS::TextUtil
        BAAS::Logging
        BAAS::OpenCV
)

# Layer 1: Transitional aggregate utility interface for existing targets during Wave 1A.
add_library(BAAS_util INTERFACE)
add_library(BAAS::Util ALIAS BAAS_util)
target_link_libraries(
        BAAS_util
        INTERFACE
        BAAS::TextUtil
        BAAS::ProcessUtil
        BAAS::Logging
        BAAS::ImageUtil
        BAAS_legacy_util
)

# Layer 1: 3-tier configuration & image template resource store.
add_library(
        BAAS_config_and_resource
        STATIC
        "${BAAS_PROJECT_PATH}/src/config/BAASConfig.cpp"
        "${BAAS_PROJECT_PATH}/src/config/BAASStaticConfig.cpp"
        "${BAAS_PROJECT_PATH}/src/config/BAASUserConfig.cpp"
        "${BAAS_PROJECT_PATH}/src/config/Server.cpp"
        "${BAAS_PROJECT_PATH}/src/BAASImageResource.cpp"
)
add_library(BAAS::ConfigAndResource ALIAS BAAS_config_and_resource)
_baas_apply_common_compile_options(BAAS_config_and_resource)
target_link_libraries(
        BAAS_config_and_resource
        PUBLIC
        BAAS::Util
        BAAS::OcrRuntimeSettings
)
