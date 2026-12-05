cmake_minimum_required(VERSION 3.22)
project(BAASWorkflowCore LANGUAGES CXX)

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
option(BAAS_AUTO_FIGHT_ENABLE_SANITIZERS "Enable ASan and UBSan" OFF)
option(BUILD_TESTING "Build Workflow Core CTest suites" ON)
if(BUILD_TESTING)
    enable_testing()
endif()

# A header-only include directory also supports dependency-isolated builds.
if(BAAS_WORKFLOW_JSON_INCLUDE_DIR)
    add_library(BAAS_workflow_json INTERFACE)
    target_include_directories(BAAS_workflow_json INTERFACE "${BAAS_WORKFLOW_JSON_INCLUDE_DIR}")
    add_library(BAAS::nlohmann_json ALIAS BAAS_workflow_json)
else()
    find_package(baas-nlohmann-json CONFIG QUIET)
    if(NOT TARGET BAAS::nlohmann_json)
        find_package(nlohmann_json CONFIG REQUIRED)
        add_library(BAAS::nlohmann_json ALIAS nlohmann_json::nlohmann_json)
    endif()
endif()

include("${BAAS_PROJECT_PATH}/cmake/BAASResources.cmake")
include("${BAAS_PROJECT_PATH}/apps/BAAS/cmake/AutoFightWorkflow.cmake")
include("${BAAS_PROJECT_PATH}/apps/BAAS/cmake/AutoFightAuthoring.cmake")
