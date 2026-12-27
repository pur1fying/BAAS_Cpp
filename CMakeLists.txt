cmake_minimum_required(VERSION 3.22)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

get_filename_component(BAAS_PROJECT_PATH "${CMAKE_CURRENT_LIST_DIR}" ABSOLUTE)

include("${CMAKE_CURRENT_LIST_DIR}/cmake/utils.cmake")
include("${CMAKE_CURRENT_LIST_DIR}/cmake/platform.cmake")
include("${CMAKE_CURRENT_LIST_DIR}/cmake/BAASResources.cmake")

BAAS_hr_LOG("PROJECT BAAS")

# Build type
if (CMAKE_BUILD_TYPE AND NOT (CMAKE_BUILD_TYPE STREQUAL "Release" OR CMAKE_BUILD_TYPE STREQUAL "Debug"))
    message(FATAL_ERROR "Invalid build type: ${CMAKE_BUILD_TYPE}. Allowed : Debug, Release")
endif()

if(CMAKE_BUILD_TYPE)
    BAAS_sub_title_LOG("BUILD TYPE: ${CMAKE_BUILD_TYPE}")
else()
    BAAS_sub_title_LOG("BUILD TYPE: not set; dependency config defaults to Release")
endif()

# Target Platform
detect_target_platform(TARGET_OS_NAME)

if(NOT DEFINED TARGET_OS_NAME)
    message(FATAL_ERROR "Unknown Target OS: ${CMAKE_SYSTEM_NAME}")
endif()

BAAS_sub_title_LOG("Target OS : ${TARGET_OS_NAME}")
include("${CMAKE_CURRENT_LIST_DIR}/cmake/BAASDependency.cmake")
include("${CMAKE_CURRENT_LIST_DIR}/cmake/BAASTarget.cmake")

if(TARGET_OS_NAME STREQUAL "Android")
    baas_setup_android_ndk()
endif()

include("${CMAKE_CURRENT_LIST_DIR}/cmake/BAASVersion.cmake")
baas_resolve_version("${BAAS_PROJECT_PATH}")
project(BAAS VERSION ${BAAS_VERSION_NUMERIC})

# git configuration
get_git_info(GIT_BRANCH git rev-parse --abbrev-ref HEAD)
baas_source_identity()
get_git_info(GIT_COMMIT_AUTHOR git log -1 --format=%an)
get_git_info(GIT_COMMIT_EMAIL  git log -1 --format=%ae)
get_git_info(GIT_COMMIT_TITLE  git log -1 --format=%s)
get_git_info(GIT_COMMIT_BODY   git log -1 --format=%b)
get_git_info(GIT_COMMIT_DATE   git log -1 --format=%cd --date=iso)

# build time
string(TIMESTAMP BUILD_TIME "%Y-%m-%d %H:%M:%S (UTC)" UTC)

BAAS_sub_title_LOG("GIT INFO")
message(STATUS "Hash        : ${GIT_COMMIT_HASH}")
message(STATUS "Branch      : ${GIT_BRANCH}")
message(STATUS "Author      : ${GIT_COMMIT_AUTHOR} <${GIT_COMMIT_EMAIL}>")
message(STATUS "Commit      : ${GIT_COMMIT_TITLE}")
message(STATUS "Date        : ${GIT_COMMIT_DATE}")
message(STATUS "Build time  : ${BUILD_TIME}")

# app & test options
option(BUILD_APP_BAAS                    "Build BAAS app"                                           OFF)
option(BUILD_BAAS_OCR                    "Build the OCR server app"                                 OFF)
option(BUILD_TESTING                     "Build BAAS CTest unit tests"                              OFF)
option(BUILD_BAAS_BENCHMARKS             "Build Google Benchmark suites"                            OFF)
option(BUILD_BAAS_NMS_BENCHMARK          "Build BAAS vs OpenCV dnn NMS Google Benchmark executable" OFF)
option(BUILD_BAAS_TOOLS                  "Build standalone battle recording and screenshot CLI tools" OFF)
option(BAAS_BUNDLE_ADB                   "Copy adb binaries into bin/"                              OFF)
option(BAAS_AUTO_FIGHT_ENABLE_SANITIZERS "Instrument Auto Fight Workflow Core with ASan and UBSan"  OFF)
option(BAAS_BUILD_WASM                   "Build Contract C WASM authoring module"                   OFF)

if(BUILD_TESTING OR BUILD_BAAS_TOOLS)
    enable_testing()
endif()

check_app_options(
        BUILD_APP_BAAS
        BUILD_BAAS_OCR
)

if(BUILD_BAAS_BENCHMARKS)
    baas_request_dependencies(benchmark opencv nlohmann_json simdutf onnxruntime)
endif()

if(BUILD_BAAS_NMS_BENCHMARK)
    baas_request_dependencies(benchmark opencv_dnn)
endif()

if(BUILD_APP_BAAS)
    option(BAAS_APP_USE_CUDA "BAAS_APP Use CUDA" OFF)
    baas_request_dependencies(opencv ffmpeg nlohmann_json cpp_httplib simdutf)
    if(BAAS_APP_USE_CUDA)
        baas_request_dependencies(
                onnxruntime PROVIDER cuda
        )
    else()
        baas_request_dependencies(onnxruntime)
    endif()
endif()

if(BUILD_BAAS_OCR)
    option(BAAS_OCR_SERVER_USE_CUDA "Ocr Server Use CUDA" OFF)
    baas_request_dependencies(opencv nlohmann_json cpp_httplib simdutf)
    if(BAAS_OCR_SERVER_USE_CUDA)
        baas_request_dependencies(
                onnxruntime PROVIDER cuda
        )
    else()
        baas_request_dependencies(onnxruntime)
    endif()
endif()

if(BUILD_TESTING)
    baas_request_dependencies(opencv nlohmann_json simdutf onnxruntime)
endif()

if(BUILD_BAAS_TOOLS)
    baas_request_dependencies(opencv nlohmann_json simdutf mcap protobuf)
endif()

if(TARGET_OS_NAME STREQUAL "Emscripten" AND BAAS_BUILD_WASM AND NOT BUILD_APP_BAAS AND NOT BUILD_BAAS_OCR)
    if(BAAS_WORKFLOW_JSON_INCLUDE_DIR)
        add_library(BAAS_workflow_json INTERFACE)
        target_include_directories(BAAS_workflow_json INTERFACE "${BAAS_WORKFLOW_JSON_INCLUDE_DIR}")
        add_library(BAAS::nlohmann_json ALIAS BAAS_workflow_json)
    else()
        find_package(baas-nlohmann-json CONFIG QUIET)
        if(NOT TARGET BAAS::nlohmann_json)
            find_package(nlohmann_json CONFIG QUIET)
            if(TARGET nlohmann_json::nlohmann_json)
                add_library(BAAS::nlohmann_json ALIAS nlohmann_json::nlohmann_json)
            else()
                set(_baas_json_single_hdr "${CMAKE_BINARY_DIR}/_deps/nlohmann_json/include/nlohmann/json.hpp")
                if(NOT EXISTS "${_baas_json_single_hdr}")
                    file(MAKE_DIRECTORY "${CMAKE_BINARY_DIR}/_deps/nlohmann_json/include/nlohmann")
                    file(DOWNLOAD
                            "https://github.com/nlohmann/json/releases/download/v3.11.3/json.hpp"
                            "${_baas_json_single_hdr}"
                            EXPECTED_HASH SHA256=9bea4c8066ef4a1c206b2be5a36302f8926f7fdc6087af5d20b417d0cf103ea6
                            SHOW_PROGRESS
                    )
                endif()
                add_library(BAAS_workflow_json INTERFACE)
                target_include_directories(BAAS_workflow_json INTERFACE "${CMAKE_BINARY_DIR}/_deps/nlohmann_json/include")
                add_library(BAAS::nlohmann_json ALIAS BAAS_workflow_json)
            endif()
        endif()
    endif()
else()
    baas_request_dependencies(nlohmann_json)
    baas_load_requested_dependencies()
endif()

if((BUILD_TESTING OR BUILD_BAAS_TOOLS) AND NOT TARGET BAAS::FFmpeg)
    find_package(baas-ffmpeg CONFIG QUIET)
endif()

baas_configure_version()

set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)

include("${CMAKE_CURRENT_LIST_DIR}/cmake/NmsBenchmark.cmake")

if(BUILD_APP_BAAS OR BUILD_BAAS_OCR OR BUILD_TESTING OR BUILD_BAAS_BENCHMARKS OR BUILD_BAAS_TOOLS)
    include("${CMAKE_CURRENT_LIST_DIR}/cmake/BAASInfraTargets.cmake")
endif()

if(BUILD_APP_BAAS OR BUILD_BAAS_OCR OR BUILD_TESTING OR BUILD_BAAS_BENCHMARKS)
    include("${CMAKE_CURRENT_LIST_DIR}/cmake/BAASInferenceTargets.cmake")
endif()

if(BUILD_APP_BAAS OR BUILD_BAAS_OCR)
    include("${CMAKE_CURRENT_LIST_DIR}/cmake/BAASOcrServerTarget.cmake")
endif()

if(BUILD_APP_BAAS OR ((BUILD_TESTING OR BUILD_BAAS_BENCHMARKS OR BUILD_BAAS_TOOLS) AND NOT TARGET_OS_NAME STREQUAL "Android"))
    include("${CMAKE_CURRENT_LIST_DIR}/cmake/BAASAutomationTargets.cmake")
endif()

include("${CMAKE_CURRENT_LIST_DIR}/cmake/SkillNameBenchmark.cmake")
include("${CMAKE_CURRENT_LIST_DIR}/cmake/NemuConvertBenchmark.cmake")
include("${CMAKE_CURRENT_LIST_DIR}/cmake/InferenceBenchmark.cmake")
include("${CMAKE_CURRENT_LIST_DIR}/cmake/BattleTools.cmake")

if(BUILD_APP_BAAS OR BAAS_BUILD_WASM)
    include("${CMAKE_CURRENT_LIST_DIR}/apps/BAAS/cmake/AutoFightWorkflow.cmake")
    include("${CMAKE_CURRENT_LIST_DIR}/apps/BAAS/cmake/AutoFightAuthoring.cmake")
endif()

set(BAAS_APP_BAAS_CPP_DIR "${CMAKE_CURRENT_LIST_DIR}/apps/BAAS")
set(BAAS_OCR_SERVER_DIR   "${CMAKE_CURRENT_LIST_DIR}/apps/ocr_server")

# --------------  BAAS APP  ------------------
if(BUILD_APP_BAAS)
    add_subdirectory(apps/BAAS)
endif()

# --------------  OCR SERVER  ----------------
if(BUILD_BAAS_OCR AND TARGET_OS_NAME STREQUAL "Android")
    add_subdirectory(apps/ocr_server)
endif()

# --------------  UNIT TESTS  ----------------
if(BUILD_TESTING AND NOT TARGET_OS_NAME STREQUAL "Android")
    add_subdirectory(tests/infra)
    add_subdirectory(tests/feature)
    add_subdirectory(tests/procedure)
    add_subdirectory(tests/stage3)
    add_subdirectory(tests/recorder)
endif()

baas_install_required_runtime_resources()
