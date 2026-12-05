cmake_minimum_required(VERSION 3.22)
project(BAASAutoFightWasm LANGUAGES CXX)

if(NOT CMAKE_SYSTEM_NAME STREQUAL "Emscripten")
    message(FATAL_ERROR "Configure the WASM module with emcmake or an Emscripten toolchain file.")
endif()

get_filename_component(BAAS_PROJECT_PATH "${CMAKE_CURRENT_LIST_DIR}/../../.." ABSOLUTE)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")

if(NOT DEFINED GIT_COMMIT_HASH OR "${GIT_COMMIT_HASH}" STREQUAL "")
    execute_process(
            COMMAND git rev-parse HEAD
            WORKING_DIRECTORY "${BAAS_PROJECT_PATH}"
            OUTPUT_VARIABLE GIT_COMMIT_HASH
            OUTPUT_STRIP_TRAILING_WHITESPACE
            ERROR_QUIET
    )
    if("${GIT_COMMIT_HASH}" STREQUAL "")
        set(GIT_COMMIT_HASH "unknown")
    endif()
endif()

set(BAAS_BUILD_WASM ON CACHE BOOL "Build Contract C WASM authoring module" FORCE)
option(BUILD_TESTING "Build WASM / Authoring tests" OFF)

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

include("${BAAS_PROJECT_PATH}/cmake/BAASResources.cmake")
include("${BAAS_PROJECT_PATH}/apps/BAAS/cmake/AutoFightWorkflow.cmake")
include("${BAAS_PROJECT_PATH}/apps/BAAS/cmake/AutoFightAuthoring.cmake")
