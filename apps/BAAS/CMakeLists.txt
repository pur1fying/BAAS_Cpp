BAAS_hr_LOG("APP BAAS")

project(BAAS_APP VERSION ${BAAS_VERSION_NUMERIC})

include(${CMAKE_CURRENT_LIST_DIR}/cmake/BAASCliCore.cmake)

if (MSVC)
    add_compile_options("$<$<C_COMPILER_ID:MSVC>:/utf-8>")
    add_compile_options("$<$<CXX_COMPILER_ID:MSVC>:/utf-8>")
    add_compile_options("$<$<C_COMPILER_ID:MSVC>:/MP>")
    add_compile_options("$<$<CXX_COMPILER_ID:MSVC>:/MP>")
    add_compile_options(/W0)
endif()

option(BAAS_BUNDLE_ADB "Copy adb binaries into bin/" ON)

set(
        _baas_app_runtime_resources
        global_config
        static_config
        scrcpy_server
        ocr_models
        yolo_models
)
if(BAAS_BUNDLE_ADB)
    list(APPEND _baas_app_runtime_resources adb)
endif()

baas_require_runtime_resources(${_baas_app_runtime_resources})

baas_copy_local_runtime_resources(
        BASE_DIR "${CMAKE_CURRENT_LIST_DIR}/resource"
        ITEMS
        config
        image
        feature
        procedure
        auto_fight_workflow
)

option(BAAS_APP_USE_CUDA "BAAS_APP Use CUDA" OFF)
message(STATUS "BAAS_APP Use CUDA : ${BAAS_APP_USE_CUDA}")

set(
        BAAS_APP_MODULE_SOURCES
        "${CMAKE_CURRENT_LIST_DIR}/src/utils.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/src/cli/ProcessControl.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/src/cli/RuntimeInstanceLock.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/src/module/auto_fight/RuntimeEventSink.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/src/module/auto_fight/RuntimeState.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/src/module/auto_fight/mcp/McpServer.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/src/module/auto_fight/auto_fight.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/src/module/auto_fight/actions/ActionFactory.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/src/module/auto_fight/actions/acc_handler.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/src/module/auto_fight/actions/auto_fight_act.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/src/module/auto_fight/actions/auto_handler.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/src/module/auto_fight/actions/base_handler.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/src/module/auto_fight/actions/restart_handler.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/src/module/auto_fight/actions/skill_handler.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/src/module/auto_fight/actions/skip_ani_handler.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/src/module/auto_fight/conditions/AndCombinedCondition.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/src/module/auto_fight/conditions/BaseCondition.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/src/module/auto_fight/conditions/BattleTimeCondition.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/src/module/auto_fight/conditions/BossHealthCondition.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/src/module/auto_fight/conditions/ConditionFactory.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/src/module/auto_fight/conditions/CostCondition.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/src/module/auto_fight/conditions/OrCombinedCondition.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/src/module/auto_fight/conditions/SkillNameCondition.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/src/module/auto_fight/conditions/condition_runtime_evaluator.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/src/module/auto_fight/screenshot_data/AccelerationPhaseUpdater.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/src/module/auto_fight/screenshot_data/AutoStateUpdater.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/src/module/auto_fight/screenshot_data/BaseDataUpdater.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/src/module/auto_fight/screenshot_data/BattleTimeUpdater.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/src/module/auto_fight/screenshot_data/BossHealthUpdater.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/src/module/auto_fight/screenshot_data/CostUpdater.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/src/module/auto_fight/screenshot_data/ObjectPositionUpdater.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/src/module/auto_fight/screenshot_data/SkillCostUpdater.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/src/module/auto_fight/screenshot_data/SkillNameUpdater.cpp"
)

if(BUILD_BAAS_DEV_TOOLS)
    list(APPEND BAAS_APP_MODULE_SOURCES "${CMAKE_CURRENT_LIST_DIR}/src/BAASDevelopUtils.cpp")
endif()

add_library(
        BAAS_auto_fight_runtime
        STATIC
        ${BAAS_APP_MODULE_SOURCES}
)

target_include_directories(
        BAAS_auto_fight_runtime
        PUBLIC
        ${CMAKE_CURRENT_LIST_DIR}/include
        ${BAAS_PROJECT_PATH}/include
        ${CMAKE_BINARY_DIR}
)

target_link_libraries(
        BAAS_auto_fight_runtime
        PUBLIC
        BAAS::Runtime
        BAAS::YoloEngine
        BAAS::AutoFightWorkflowNative
        BAAS::AutoFightAuthoringNative
        BAAS::LocalHttp
)

if(WIN32)
    target_link_libraries(BAAS_auto_fight_runtime PRIVATE bcrypt advapi32)
endif()

if(BUILD_BAAS_DEV_TOOLS)
    target_compile_definitions(
            BAAS_auto_fight_runtime
            PUBLIC
            BAAS_ENABLE_DEV_TOOLS
    )
endif()

add_executable(
        BAAS_APP
        main.cpp
        src/cli/VersionCommand.cpp
        src/cli/CrashReport.cpp
        src/cli/CliParser.cpp
        src/cli/InfoCommand.cpp
        src/cli/OcrCommand.cpp
        src/cli/OcrServeCommand.cpp
        src/cli/OcrConnection.cpp
)

set_property(SOURCE
        src/cli/VersionCommand.cpp
        src/cli/InfoCommand.cpp
        src/cli/OcrCommand.cpp
        src/cli/OcrConnection.cpp
        APPEND PROPERTY OBJECT_DEPENDS "${CMAKE_BINARY_DIR}/BAAS_version.h"
)

if(DEFINED GIT_COMMIT_HASH AND NOT "${GIT_COMMIT_HASH}" STREQUAL "")
    target_compile_definitions(BAAS_APP PRIVATE BAAS_GIT_COMMIT="${GIT_COMMIT_HASH}")
else()
    target_compile_definitions(BAAS_APP PRIVATE BAAS_GIT_COMMIT="unknown")
endif()

target_link_libraries(
        BAAS_APP
        PRIVATE
        BAAS_auto_fight_runtime
        BAAS::OcrServer
        BAAS::RemoteOcrClient
)

include(${CMAKE_CURRENT_LIST_DIR}/cmake/${TARGET_OS_NAME}.cmake)
include(${CMAKE_CURRENT_LIST_DIR}/cmake/BAASAppHost.cmake)

if(BUILD_TESTING AND NOT TARGET_OS_NAME STREQUAL "Android")
    add_test(
            NAME BAAS_version_cli_test
            COMMAND "${Python3_EXECUTABLE}" "${BAAS_PROJECT_PATH}/tests/infra/version_cli_test.py"
                    "$<TARGET_FILE:BAAS_APP>" "${CMAKE_COMMAND}" "${BAAS_VERSION_STRING}" "${GIT_COMMIT_HASH}"
    )
    add_test(
            NAME CliParserTest
            COMMAND "${Python3_EXECUTABLE}" "${BAAS_PROJECT_PATH}/tests/infra/cli_parser_test.py"
                    "$<TARGET_FILE:BAAS_APP>"
    )
    add_test(
            NAME OcrServerProtocolTest
            COMMAND "${Python3_EXECUTABLE}" "${BAAS_PROJECT_PATH}/tests/infra/ocr_server_protocol_test.py"
                    "$<TARGET_FILE:BAAS_APP>"
    )
    set_tests_properties(CliParserTest OcrServerProtocolTest PROPERTIES TIMEOUT 90)
    add_executable(RemoteOcrClientTest "${BAAS_PROJECT_PATH}/tests/infra/RemoteOcrClientTest.cpp")
    target_link_libraries(RemoteOcrClientTest PRIVATE BAAS::RemoteOcrClient BAAS::OcrServer)
    set_target_properties(RemoteOcrClientTest PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/tests/bin")
    add_test(NAME RemoteOcrClientTest COMMAND RemoteOcrClientTest WORKING_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
    set_tests_properties(RemoteOcrClientTest PROPERTIES TIMEOUT 60)
    set(_baas_autofight_test_dir "${CMAKE_BINARY_DIR}/tests/bin")
    add_executable(CrashReportProbe
            "${BAAS_PROJECT_PATH}/tests/infra/CrashReportProbe.cpp"
            src/cli/CrashReport.cpp
    )
    target_include_directories(CrashReportProbe PRIVATE include "${BAAS_PROJECT_PATH}/include")
    if(WIN32)
        target_sources(CrashReportProbe PRIVATE src/cli/RuntimeInstanceLock.cpp)
        target_link_libraries(CrashReportProbe PRIVATE BAAS::nlohmann_json advapi32 bcrypt)
    endif()
    set_target_properties(CrashReportProbe PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${_baas_autofight_test_dir}")
    add_test(
            NAME CrashReportTest
            COMMAND "${Python3_EXECUTABLE}" "${BAAS_PROJECT_PATH}/tests/infra/crash_report_test.py"
                    "$<TARGET_FILE:CrashReportProbe>"
    )
    set_tests_properties(CrashReportTest PROPERTIES TIMEOUT 45)
    add_executable(
            AutoFightExecutionTest
            "${BAAS_PROJECT_PATH}/tests/auto_fight_workflow/native/AutoFightExecutionTest.cpp"
    )
    set_target_properties(
            AutoFightExecutionTest
            PROPERTIES
            RUNTIME_OUTPUT_DIRECTORY "${_baas_autofight_test_dir}"
    )
    baas_link_runtime_target(
            AutoFightExecutionTest
            SCOPE PRIVATE
            DESTINATION "${_baas_autofight_test_dir}"
            LIBRARIES
            BAAS_auto_fight_runtime
            PACKAGES
            baas-onnxruntime
    )
    add_test(
            NAME BAAS_auto_fight_execution_test
            COMMAND AutoFightExecutionTest
    )
    add_test(
            NAME BAAS_app_check_cli_test
            COMMAND "${Python3_EXECUTABLE}"
                    "${BAAS_PROJECT_PATH}/tests/auto_fight_workflow/native/workflow_check_cli_test.py"
                    "$<TARGET_FILE:BAAS_APP>"
                    "${BAAS_PROJECT_PATH}"
                    --check
    )
    add_test(
            NAME BAAS_mcp_server_cli_test
            COMMAND "${Python3_EXECUTABLE}"
                    "${BAAS_PROJECT_PATH}/tests/auto_fight_workflow/native/mcp_server_cli_test.py"
                    "$<TARGET_FILE:BAAS_APP>"
    )
endif()
