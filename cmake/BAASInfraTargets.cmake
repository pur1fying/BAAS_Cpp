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
_baas_apply_common_compile_options(BAAS_core_types)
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

# Layer 1: Runtime paths, unified logger, string/chrono/random/system/image utilities.
add_library(
        BAAS_util
        STATIC
        "${BAAS_PROJECT_PATH}/src/BAASGlobals.cpp"
        "${BAAS_PROJECT_PATH}/src/RuntimePaths.cpp"
        "${BAAS_PROJECT_PATH}/src/BAASLogger.cpp"
        "${BAAS_PROJECT_PATH}/src/ScreenshotFrame.cpp"
        "${BAAS_PROJECT_PATH}/src/utils/BAASChronoUtil.cpp"
        "${BAAS_PROJECT_PATH}/src/utils/BAASNpyIO.cpp"
        "${BAAS_PROJECT_PATH}/src/utils/BAASRandomUtil.cpp"
        "${BAAS_PROJECT_PATH}/src/utils/BAASStringUtil.cpp"
        "${BAAS_PROJECT_PATH}/src/utils/BAASSystemUtil.cpp"
        "${BAAS_PROJECT_PATH}/src/utils/BAASWaitTimer.cpp"
        "${BAAS_PROJECT_PATH}/src/utils/BAASImageNms.cpp"
        "${BAAS_PROJECT_PATH}/src/utils/BAASImageUtil.cpp"
)
add_library(BAAS::Util ALIAS BAAS_util)
set_property(SOURCE "${BAAS_PROJECT_PATH}/src/BAASGlobals.cpp"
        APPEND PROPERTY OBJECT_DEPENDS "${CMAKE_BINARY_DIR}/BAAS_version.h")
if(WIN32)
    target_compile_definitions(BAAS_util PUBLIC SPDLOG_WCHAR_FILENAMES)
endif()
_baas_apply_common_compile_options(BAAS_util)
target_include_directories(
        BAAS_util
        PRIVATE
        "${CMAKE_BINARY_DIR}"
)
target_link_libraries(
        BAAS_util
        PUBLIC
        BAAS::CoreTypes
        BAAS::spdlog
        BAAS::simdutf
        BAAS::OpenCV
)
if(TARGET_OS_NAME STREQUAL "Windows")
    target_link_libraries(BAAS_util PUBLIC ws2_32)
endif()

# Layer 1: 3-tier configuration & image template resource store.
add_library(
        BAAS_config_and_resource
        STATIC
        "${BAAS_PROJECT_PATH}/src/config/BAASConfig.cpp"
        "${BAAS_PROJECT_PATH}/src/config/BAASStaticConfig.cpp"
        "${BAAS_PROJECT_PATH}/src/config/BAASGlobalSetting.cpp"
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
)
