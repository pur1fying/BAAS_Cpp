BAAS_hr_LOG("APP BAAS")

include(${CMAKE_CURRENT_LIST_DIR}/cmake/Version.cmake)

project(BAAS_APP VERSION ${BAAS_APP_VERSION})

configure_file(
        ${CMAKE_CURRENT_LIST_DIR}/cmake/version.h.in
        ${CMAKE_BINARY_DIR}/BAAS_APP_version.h
)

configure_file(
        ${CMAKE_CURRENT_LIST_DIR}/cmake/version.txt.in
        ${CMAKE_BINARY_DIR}/BAAS_APP_version.txt
)

if (MSVC)
    add_compile_options("$<$<C_COMPILER_ID:MSVC>:/utf-8>")
    add_compile_options("$<$<CXX_COMPILER_ID:MSVC>:/utf-8>")
    add_compile_options("$<$<C_COMPILER_ID:MSVC>:/MP>")
    add_compile_options("$<$<CXX_COMPILER_ID:MSVC>:/MP>")
    add_compile_options(/W0)
endif()

baas_require_runtime_resources(
        global_config
        static_config
        adb
        scrcpy_server
        ocr_models
        yolo_models
)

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
        BAAS_RUNTIME_REMAINING_SOURCES
        "${BAAS_PROJECT_PATH}/src/BAAS.cpp"
        "${BAAS_PROJECT_PATH}/src/device/BAASAdbUtils.cpp"
        "${BAAS_PROJECT_PATH}/src/device/BAASConnection.cpp"
        "${BAAS_PROJECT_PATH}/src/device/BAASConnectionAttr.cpp"
        "${BAAS_PROJECT_PATH}/src/device/BAASLdopengl.cpp"
        "${BAAS_PROJECT_PATH}/src/device/BAASNemu.cpp"
        "${BAAS_PROJECT_PATH}/src/device/BAASScrcpyClient.cpp"
        "${BAAS_PROJECT_PATH}/src/device/control/AdbControl.cpp"
        "${BAAS_PROJECT_PATH}/src/device/control/BAASControl.cpp"
        "${BAAS_PROJECT_PATH}/src/device/control/BaseControl.cpp"
        "${BAAS_PROJECT_PATH}/src/device/control/NemuControl.cpp"
        "${BAAS_PROJECT_PATH}/src/device/control/ScrcpyControl.cpp"
        "${BAAS_PROJECT_PATH}/src/device/screenshot/AdbScreenshot.cpp"
        "${BAAS_PROJECT_PATH}/src/device/screenshot/BAASScreenshot.cpp"
        "${BAAS_PROJECT_PATH}/src/device/screenshot/BaseScreenshot.cpp"
        "${BAAS_PROJECT_PATH}/src/device/screenshot/LDOpenGLScreenshot.cpp"
        "${BAAS_PROJECT_PATH}/src/device/screenshot/NemuScreenshot.cpp"
        "${BAAS_PROJECT_PATH}/src/device/screenshot/ScrcpyScreenshot.cpp"
        "${BAAS_PROJECT_PATH}/src/device/utils.cpp"
        "${BAAS_PROJECT_PATH}/src/feature/BAASFeature.cpp"
        "${BAAS_PROJECT_PATH}/src/feature/BaseFeature.cpp"
        "${BAAS_PROJECT_PATH}/src/feature/FilterRGBMatchTemplateFeature.cpp"
        "${BAAS_PROJECT_PATH}/src/feature/JudgePointRGBRangeFeature.cpp"
        "${BAAS_PROJECT_PATH}/src/feature/MatchTemplateFeature.cpp"
        "${BAAS_PROJECT_PATH}/src/ocr/AngleNet.cpp"
        "${BAAS_PROJECT_PATH}/src/ocr/BAASOCR.cpp"
        "${BAAS_PROJECT_PATH}/src/ocr/CrnnNet.cpp"
        "${BAAS_PROJECT_PATH}/src/ocr/DbNet.cpp"
        "${BAAS_PROJECT_PATH}/src/ocr/OcrLite.cpp"
        "${BAAS_PROJECT_PATH}/src/ocr/OcrUtils.cpp"
        "${BAAS_PROJECT_PATH}/src/ocr/clipper.cpp"
        "${BAAS_PROJECT_PATH}/src/procedure/AppearThenClickProcedure.cpp"
        "${BAAS_PROJECT_PATH}/src/procedure/BaseProcedure.cpp"
        "${BAAS_PROJECT_PATH}/src/yolo/BAAS_yolo.cpp"
        "${BAAS_PROJECT_PATH}/src/yolo/yolo_d.cpp"
)

set(
        BAAS_APP_MODULE_SOURCES
        "${CMAKE_CURRENT_LIST_DIR}/src/utils.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/src/module/auto_fight/RuntimeState.cpp"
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

add_executable(
        BAAS_APP
        main.cpp
        ${BAAS_RUNTIME_REMAINING_SOURCES}
        ${BAAS_APP_MODULE_SOURCES}
)

if(BUILD_BAAS_DEV_TOOLS)
    target_compile_definitions(
            BAAS_APP
            PRIVATE
            BAAS_ENABLE_DEV_TOOLS
    )
endif()

target_link_libraries(
        BAAS_APP
        PRIVATE
        BAAS::ConfigAndResource
        BAAS::Ipc
        BAAS::AutoFightWorkflowNative
)

target_include_directories(
        BAAS_APP
        PRIVATE
        ${CMAKE_CURRENT_LIST_DIR}/include
        ${BAAS_PROJECT_PATH}/include
        ${CMAKE_BINARY_DIR}
)

include(${CMAKE_CURRENT_LIST_DIR}/cmake/${TARGET_OS_NAME}.cmake)
