# Portable parser and native file adapter; deferred authoring/schema are not linked.
find_package(Python3 COMPONENTS Interpreter REQUIRED)

if(BUILD_APP_BAAS OR NOT BAAS_WORKFLOW_MODEL_DIR)
    baas_fetch_resources(yolo_models)
    set(BAAS_WORKFLOW_MODEL_DIR "${BAAS_FETCHED_RESOURCE_ROOT}/yolo_models")
endif()
set(BAAS_WORKFLOW_IMAGE_DIR "${BAAS_PROJECT_PATH}/apps/BAAS/resource/image")
set(BAAS_WORKFLOW_GENERATED_SOURCE "${CMAKE_CURRENT_BINARY_DIR}/generated/WorkflowResources.cpp")
file(GLOB_RECURSE BAAS_WORKFLOW_RESOURCE_INPUTS CONFIGURE_DEPENDS
        "${BAAS_WORKFLOW_IMAGE_DIR}/*.json" "${BAAS_WORKFLOW_IMAGE_DIR}/*.png"
        "${BAAS_WORKFLOW_MODEL_DIR}/*.yaml" "${BAAS_WORKFLOW_MODEL_DIR}/*.onnx")
add_custom_command(
        OUTPUT "${BAAS_WORKFLOW_GENERATED_SOURCE}"
        COMMAND "${Python3_EXECUTABLE}" "${BAAS_PROJECT_PATH}/tools/auto_fight_workflow/generate_resources.py"
                --static "${BAAS_PROJECT_PATH}/resource/static.json"
                --images "${BAAS_WORKFLOW_IMAGE_DIR}"
                --models "${BAAS_WORKFLOW_MODEL_DIR}"
                --output "${BAAS_WORKFLOW_GENERATED_SOURCE}"
        DEPENDS "${BAAS_PROJECT_PATH}/tools/auto_fight_workflow/generate_resources.py"
                "${BAAS_PROJECT_PATH}/resource/static.json"
                "${BAAS_PROJECT_PATH}/resources.lock.json" ${BAAS_WORKFLOW_RESOURCE_INPUTS}
        VERBATIM
)
set(BAAS_WORKFLOW_CORE_SOURCES
        "${BAAS_PROJECT_PATH}/apps/BAAS/src/module/auto_fight/workflow/WorkflowModel.cpp"
        "${BAAS_PROJECT_PATH}/apps/BAAS/src/module/auto_fight/workflow/ParseFields.cpp"
        "${BAAS_PROJECT_PATH}/apps/BAAS/src/module/auto_fight/workflow/ActionParser.cpp"
        "${BAAS_PROJECT_PATH}/apps/BAAS/src/module/auto_fight/workflow/ConditionParser.cpp"
        "${BAAS_PROJECT_PATH}/apps/BAAS/src/module/auto_fight/workflow/StateParser.cpp"
        "${BAAS_PROJECT_PATH}/apps/BAAS/src/module/auto_fight/workflow/WorkflowBasicInfoParser.cpp"
        "${BAAS_PROJECT_PATH}/apps/BAAS/src/module/auto_fight/workflow/WorkflowGraph.cpp"
        "${BAAS_PROJECT_PATH}/apps/BAAS/src/module/auto_fight/workflow/WorkflowParser.cpp"
        "${BAAS_WORKFLOW_GENERATED_SOURCE}"
)
add_library(BAAS_auto_fight_workflow_core STATIC ${BAAS_WORKFLOW_CORE_SOURCES})
add_library(BAAS::AutoFightWorkflowCore ALIAS BAAS_auto_fight_workflow_core)
target_compile_features(BAAS_auto_fight_workflow_core PUBLIC cxx_std_20)
target_include_directories(BAAS_auto_fight_workflow_core PUBLIC
        "${BAAS_PROJECT_PATH}/apps/BAAS/include"
        "${BAAS_PROJECT_PATH}/include")
target_link_libraries(BAAS_auto_fight_workflow_core PUBLIC BAAS::nlohmann_json)
# Support the existing Debug preset that uses Release-only header-library metadata.
get_target_property(_json_includes BAAS::nlohmann_json INTERFACE_INCLUDE_DIRECTORIES)
if(_json_includes)
    string(REPLACE "$<CONFIG:Release>" "$<CONFIG:Debug>" _json_debug_includes "${_json_includes}")
    target_include_directories(BAAS_auto_fight_workflow_core SYSTEM PUBLIC ${_json_includes} ${_json_debug_includes})
endif()
if(MSVC)
    target_compile_options(BAAS_auto_fight_workflow_core PUBLIC /utf-8)
endif()
if(BAAS_AUTO_FIGHT_ENABLE_SANITIZERS)
    if(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
        message(FATAL_ERROR "Sanitizers require Clang or GCC")
    endif()
    target_compile_options(BAAS_auto_fight_workflow_core PUBLIC -fno-omit-frame-pointer -fsanitize=address,undefined)
    target_link_options(BAAS_auto_fight_workflow_core PUBLIC -fsanitize=address,undefined)
endif()

if(NOT EMSCRIPTEN)
    # Layer 1/3 pure native workflow file adapter (zero Layer 4 CLI dependency).
    add_library(BAAS_auto_fight_workflow_native STATIC
            "${BAAS_PROJECT_PATH}/apps/BAAS/src/module/auto_fight/workflow/WorkflowFileParser.cpp")
    add_library(BAAS::AutoFightWorkflowNative ALIAS BAAS_auto_fight_workflow_native)
    target_link_libraries(BAAS_auto_fight_workflow_native
            PUBLIC BAAS::AutoFightWorkflowCore)

    # Layer 4 workflow check CLI adapter (linked only by BAAS_APP and baas_workflow_check).
    include("${BAAS_PROJECT_PATH}/apps/BAAS/cmake/BAASCliCore.cmake")
    add_library(BAAS_workflow_check_cli STATIC
            "${BAAS_PROJECT_PATH}/apps/BAAS/src/module/auto_fight/workflow/WorkflowCheckCli.cpp")
    add_library(BAAS::WorkflowCheckCli ALIAS BAAS_workflow_check_cli)
    _baas_cli_apply_strict_options(BAAS_workflow_check_cli)
    target_link_libraries(BAAS_workflow_check_cli
            PUBLIC BAAS::AutoFightWorkflowNative
            PRIVATE BAAS::CliCore)
endif()

if(NOT EMSCRIPTEN AND NOT TARGET_OS_NAME STREQUAL "Android")
    add_executable(baas_workflow_check
            "${BAAS_PROJECT_PATH}/apps/BAAS/src/workflow_check_main.cpp")
    target_link_libraries(baas_workflow_check PRIVATE BAAS::WorkflowCheckCli BAAS::CliCore)
    if(DEFINED GIT_COMMIT_HASH AND NOT "${GIT_COMMIT_HASH}" STREQUAL "")
        target_compile_definitions(baas_workflow_check PRIVATE BAAS_GIT_COMMIT="${GIT_COMMIT_HASH}")
    else()
        target_compile_definitions(baas_workflow_check PRIVATE BAAS_GIT_COMMIT="unknown")
    endif()
    set(_baas_workflow_check_out "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}")
    if(NOT _baas_workflow_check_out)
        set(_baas_workflow_check_out "${CMAKE_BINARY_DIR}/bin")
    endif()
    set_target_properties(baas_workflow_check PROPERTIES
            RUNTIME_OUTPUT_DIRECTORY "${_baas_workflow_check_out}"
            RUNTIME_OUTPUT_DIRECTORY_DEBUG "${_baas_workflow_check_out}"
            RUNTIME_OUTPUT_DIRECTORY_RELEASE "${_baas_workflow_check_out}"
            RUNTIME_OUTPUT_DIRECTORY_RELWITHDEBINFO "${_baas_workflow_check_out}"
            RUNTIME_OUTPUT_DIRECTORY_MINSIZEREL "${_baas_workflow_check_out}"
    )
endif()

option(BAAS_BUILD_WORKFLOW_FUZZER "Build libFuzzer harness for Workflow Core" OFF)
if(BAAS_BUILD_WORKFLOW_FUZZER)
    add_executable(BAAS_workflow_fuzzer
            "${BAAS_PROJECT_PATH}/fuzz/auto_fight_workflow/WorkflowFuzzer.cpp")
    target_link_libraries(BAAS_workflow_fuzzer PRIVATE BAAS::AutoFightWorkflowCore)
    target_compile_options(BAAS_workflow_fuzzer PRIVATE -fsanitize=fuzzer)
    target_link_options(BAAS_workflow_fuzzer PRIVATE -fsanitize=fuzzer)
endif()

if(BUILD_TESTING AND NOT TARGET_OS_NAME STREQUAL "Android")
    function(_baas_configure_workflow_test_binary target_name)
        set_target_properties(${target_name} PROPERTIES
                RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/tests/bin"
                RUNTIME_OUTPUT_DIRECTORY_DEBUG "${CMAKE_BINARY_DIR}/tests/bin"
                RUNTIME_OUTPUT_DIRECTORY_RELEASE "${CMAKE_BINARY_DIR}/tests/bin"
                RUNTIME_OUTPUT_DIRECTORY_RELWITHDEBINFO "${CMAKE_BINARY_DIR}/tests/bin"
                RUNTIME_OUTPUT_DIRECTORY_MINSIZEREL "${CMAKE_BINARY_DIR}/tests/bin"
        )
        if(COMMAND baas_copy_conan_runtime_dlls)
            baas_copy_conan_runtime_dlls(${target_name})
        endif()
    endfunction()

    add_executable(BAAS_workflow_parser_test
            "${BAAS_PROJECT_PATH}/tests/auto_fight_workflow/native/WorkflowParserTest.cpp")
    target_link_libraries(BAAS_workflow_parser_test PRIVATE BAAS::AutoFightWorkflowNative)
    target_include_directories(BAAS_workflow_parser_test PRIVATE
            "${BAAS_PROJECT_PATH}/apps/BAAS/src/module/auto_fight/workflow")
    target_compile_definitions(BAAS_workflow_parser_test PRIVATE
            BAAS_WORKFLOW_SOURCE_ROOT="${BAAS_PROJECT_PATH}")
    _baas_configure_workflow_test_binary(BAAS_workflow_parser_test)
    add_test(NAME BAASWorkflowParserTest COMMAND BAAS_workflow_parser_test)

    add_executable(BAAS_workflow_runtime_test
            "${BAAS_PROJECT_PATH}/tests/auto_fight_workflow/native/WorkflowRuntimeTest.cpp"
            "${BAAS_PROJECT_PATH}/apps/BAAS/src/module/auto_fight/RuntimeState.cpp"
            "${BAAS_PROJECT_PATH}/apps/BAAS/src/module/auto_fight/conditions/AndCombinedCondition.cpp"
            "${BAAS_PROJECT_PATH}/apps/BAAS/src/module/auto_fight/conditions/BaseCondition.cpp"
            "${BAAS_PROJECT_PATH}/apps/BAAS/src/module/auto_fight/conditions/BattleTimeCondition.cpp"
            "${BAAS_PROJECT_PATH}/apps/BAAS/src/module/auto_fight/conditions/BossHealthCondition.cpp"
            "${BAAS_PROJECT_PATH}/apps/BAAS/src/module/auto_fight/conditions/ConditionFactory.cpp"
            "${BAAS_PROJECT_PATH}/apps/BAAS/src/module/auto_fight/conditions/CostCondition.cpp"
            "${BAAS_PROJECT_PATH}/apps/BAAS/src/module/auto_fight/conditions/OrCombinedCondition.cpp"
            "${BAAS_PROJECT_PATH}/apps/BAAS/src/module/auto_fight/conditions/SkillNameCondition.cpp"
            "${BAAS_PROJECT_PATH}/apps/BAAS/src/module/auto_fight/conditions/condition_runtime_evaluator.cpp")
    target_link_libraries(BAAS_workflow_runtime_test PRIVATE BAAS::AutoFightWorkflowCore)
    _baas_configure_workflow_test_binary(BAAS_workflow_runtime_test)
    add_test(NAME BAASWorkflowRuntimeTest COMMAND BAAS_workflow_runtime_test)

    set(_baas_workflow_core_sources_copy "${BAAS_WORKFLOW_CORE_SOURCES}")
    list(JOIN _baas_workflow_core_sources_copy "|" _baas_workflow_core_sources_joined)
    add_test(
            NAME BAASWorkflowDependencyBoundaryTest
            COMMAND "${Python3_EXECUTABLE}"
                    "${BAAS_PROJECT_PATH}/tests/auto_fight_workflow/native/dependency_boundary_test.py"
                    "${BAAS_PROJECT_PATH}"
                    "${CMAKE_BINARY_DIR}"
                    "${CMAKE_CXX_COMPILER}"
                    "${CMAKE_GENERATOR}"
                    "$<JOIN:$<TARGET_PROPERTY:BAAS_auto_fight_workflow_core,INCLUDE_DIRECTORIES>,|>"
                    "$<IF:$<BOOL:$<CONFIG>>,$<CONFIG>,Release>"
                    "${CMAKE_MAKE_PROGRAM}"
                    "${_baas_workflow_core_sources_joined}"
    )
    if(WIN32)
        set(_baas_boundary_env_mods "")
        if(DEFINED CMAKE_RC_COMPILER AND NOT "${CMAKE_RC_COMPILER}" STREQUAL "" AND NOT "${CMAKE_RC_COMPILER}" MATCHES "NOTFOUND")
            file(TO_CMAKE_PATH "${CMAKE_RC_COMPILER}" _baas_rc_path)
            get_filename_component(_baas_rc_dir "${_baas_rc_path}" DIRECTORY)
            list(APPEND _baas_boundary_env_mods "RC=set:${_baas_rc_path}")
            list(APPEND _baas_boundary_env_mods "PATH=path_list_prepend:${_baas_rc_dir}")
        endif()
        if(DEFINED CMAKE_MT AND NOT "${CMAKE_MT}" STREQUAL "" AND NOT "${CMAKE_MT}" MATCHES "NOTFOUND")
            file(TO_CMAKE_PATH "${CMAKE_MT}" _baas_mt_path)
            get_filename_component(_baas_mt_dir "${_baas_mt_path}" DIRECTORY)
            list(APPEND _baas_boundary_env_mods "PATH=path_list_prepend:${_baas_mt_dir}")
        endif()
        if(DEFINED CMAKE_CXX_COMPILER AND NOT "${CMAKE_CXX_COMPILER}" STREQUAL "")
            file(TO_CMAKE_PATH "${CMAKE_CXX_COMPILER}" _baas_cxx_path)
            get_filename_component(_baas_cxx_dir "${_baas_cxx_path}" DIRECTORY)
            list(APPEND _baas_boundary_env_mods "PATH=path_list_prepend:${_baas_cxx_dir}")
        endif()
        if(DEFINED ENV{INCLUDE} AND NOT "$ENV{INCLUDE}" STREQUAL "")
            set(_baas_inc_dirs "$ENV{INCLUDE}")
            foreach(_baas_dir IN LISTS _baas_inc_dirs)
                if(NOT "${_baas_dir}" STREQUAL "")
                    file(TO_CMAKE_PATH "${_baas_dir}" _baas_dir_norm)
                    list(APPEND _baas_boundary_env_mods "INCLUDE=path_list_append:${_baas_dir_norm}")
                endif()
            endforeach()
        endif()
        if(DEFINED ENV{LIB} AND NOT "$ENV{LIB}" STREQUAL "")
            set(_baas_lib_dirs "$ENV{LIB}")
            foreach(_baas_dir IN LISTS _baas_lib_dirs)
                if(NOT "${_baas_dir}" STREQUAL "")
                    file(TO_CMAKE_PATH "${_baas_dir}" _baas_dir_norm)
                    list(APPEND _baas_boundary_env_mods "LIB=path_list_append:${_baas_dir_norm}")
                endif()
            endforeach()
        endif()
        if(_baas_boundary_env_mods)
            set_tests_properties(
                    BAASWorkflowDependencyBoundaryTest
                    PROPERTIES ENVIRONMENT_MODIFICATION "${_baas_boundary_env_mods}"
            )
        endif()
    endif()

    add_test(
            NAME BAASWorkflowResourceGeneratorTest
            COMMAND "${Python3_EXECUTABLE}"
                    "${BAAS_PROJECT_PATH}/tests/auto_fight_workflow/native/resource_generator_test.py"
                    "${BAAS_PROJECT_PATH}"
    )

    if(TARGET baas_workflow_check)
        add_test(
                NAME BAASWorkflowCheckCliTest
                COMMAND "${Python3_EXECUTABLE}"
                        "${BAAS_PROJECT_PATH}/tests/auto_fight_workflow/native/workflow_check_cli_test.py"
                        "$<TARGET_FILE:baas_workflow_check>"
                        "${BAAS_PROJECT_PATH}"
        )
    endif()
endif()
