include_guard(GLOBAL)

if(NOT BUILD_BAAS_TOOLS AND NOT (BUILD_TESTING AND NOT TARGET_OS_NAME STREQUAL "Android"))
    return()
endif()

add_library(
        BAAS_battle_recorder
        STATIC
        "${BAAS_PROJECT_PATH}/apps/tools/battle_recorder/src/AsyncPngWriter.cpp"
        "${BAAS_PROJECT_PATH}/apps/tools/battle_recorder/src/TimelineJournal.cpp"
        "${BAAS_PROJECT_PATH}/apps/tools/battle_recorder/src/BattleFrameRecorder.cpp"
)
add_library(BAAS::BattleRecorder ALIAS BAAS_battle_recorder)
target_compile_features(BAAS_battle_recorder PUBLIC cxx_std_20)
if(MSVC)
    target_compile_options(
            BAAS_battle_recorder
            PRIVATE
            /utf-8
            /MP
    )
endif()
target_include_directories(
        BAAS_battle_recorder
        PUBLIC
        "${BAAS_PROJECT_PATH}/apps/tools/battle_recorder/include"
        "${BAAS_PROJECT_PATH}/include"
)
target_link_libraries(
        BAAS_battle_recorder
        PUBLIC
        BAAS::Device
)

if(NOT BUILD_BAAS_TOOLS)
    return()
endif()

set(_baas_tool_packages baas-opencv baas-spdlog baas-simdutf)
if(TARGET BAAS::FFmpeg)
    list(APPEND _baas_tool_packages baas-ffmpeg)
endif()

add_executable(
        baas_screenshot_bench
        "${BAAS_PROJECT_PATH}/apps/tools/battle_recorder/baas_screenshot_bench.cpp"
)
target_compile_features(baas_screenshot_bench PRIVATE cxx_std_20)
if(MSVC)
    target_compile_options(baas_screenshot_bench PRIVATE /utf-8 /MP)
endif()
target_include_directories(
        baas_screenshot_bench
        PRIVATE
        "${BAAS_PROJECT_PATH}/include"
        "${BAAS_PROJECT_PATH}/apps/tools/battle_recorder/include"
        "${CMAKE_BINARY_DIR}"
)
baas_link_runtime_target(
        baas_screenshot_bench
        SCOPE PRIVATE
        LIBRARIES
        BAAS::BattleRecorder
        BAAS::Device
        PACKAGES
        ${_baas_tool_packages}
)

add_executable(
        baas_battle_collector
        "${BAAS_PROJECT_PATH}/apps/tools/battle_recorder/baas_battle_collector.cpp"
)
target_compile_features(baas_battle_collector PRIVATE cxx_std_20)
if(MSVC)
    target_compile_options(baas_battle_collector PRIVATE /utf-8 /MP)
endif()
target_include_directories(
        baas_battle_collector
        PRIVATE
        "${BAAS_PROJECT_PATH}/include"
        "${BAAS_PROJECT_PATH}/apps/tools/battle_recorder/include"
        "${CMAKE_BINARY_DIR}"
)
baas_link_runtime_target(
        baas_battle_collector
        SCOPE PRIVATE
        LIBRARIES
        BAAS::BattleRecorder
        BAAS::Device
        PACKAGES
        ${_baas_tool_packages}
)
