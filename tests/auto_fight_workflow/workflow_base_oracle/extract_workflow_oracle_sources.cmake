if(NOT DEFINED REPOSITORY_ROOT OR NOT DEFINED OUTPUT_ROOT)
    message(FATAL_ERROR "REPOSITORY_ROOT and OUTPUT_ROOT are required")
endif()

set(BASE_COMMIT "14070d5a79b82fb6fd8ec6a6539fef371e9b6aed")
set(BASE_FILE "apps/BAAS/src/module/auto_fight/auto_fight.cpp")
get_filename_component(BASE_DIRECTORY "${OUTPUT_ROOT}/${BASE_FILE}" DIRECTORY)
file(MAKE_DIRECTORY "${BASE_DIRECTORY}")
execute_process(
    COMMAND git -C "${REPOSITORY_ROOT}" show "${BASE_COMMIT}:${BASE_FILE}"
    OUTPUT_FILE "${OUTPUT_ROOT}/${BASE_FILE}"
    RESULT_VARIABLE GIT_RESULT
    ERROR_VARIABLE GIT_ERROR)
if(NOT GIT_RESULT EQUAL 0)
    message(FATAL_ERROR "Failed to extract ${BASE_FILE}: ${GIT_ERROR}")
endif()

file(READ "${OUTPUT_ROOT}/${BASE_FILE}" AUTO_FIGHT_SOURCE)
function(APPEND_SLICE OUTPUT_PATH START_MARKER END_MARKER)
    string(FIND "${AUTO_FIGHT_SOURCE}" "${START_MARKER}" START_INDEX)
    string(FIND "${AUTO_FIGHT_SOURCE}" "${END_MARKER}" END_INDEX)
    if(START_INDEX LESS 0 OR END_INDEX LESS 0 OR NOT START_INDEX LESS END_INDEX)
        message(FATAL_ERROR "Unable to extract workflow slice ${START_MARKER} -> ${END_MARKER}")
    endif()
    math(EXPR SLICE_LENGTH "${END_INDEX} - ${START_INDEX}")
    string(SUBSTRING "${AUTO_FIGHT_SOURCE}" ${START_INDEX} ${SLICE_LENGTH} SOURCE_SLICE)
    file(APPEND "${OUTPUT_PATH}" "${SOURCE_SLICE}\n")
endfunction()

set(DISPATCH_SOURCE "${OUTPUT_ROOT}/workflow_dispatch.cpp")
file(WRITE "${DISPATCH_SOURCE}" "#include \"workflow_dispatch_shim.h\"\n\nBAAS_NAMESPACE_BEGIN\n\n")
APPEND_SLICE("${DISPATCH_SOURCE}" "void AutoFight::_init_all_state()" "void AutoFight::display_all_state()")
APPEND_SLICE("${DISPATCH_SOURCE}" "void AutoFight::_state_pre_check()" "/*\n * Returns:\n *      true  --> need to transit")
APPEND_SLICE("${DISPATCH_SOURCE}" "void AutoFight::_state_cond_j()" "/*\n * Returns:\n *          std::nullopt --> pending")
APPEND_SLICE("${DISPATCH_SOURCE}" "bool AutoFight::_try_default_trans()" "void AutoFight::_init_actions()")
file(APPEND "${DISPATCH_SOURCE}" "\nBAAS_NAMESPACE_END\n")
file(WRITE "${OUTPUT_ROOT}/base-source.stamp" "${BASE_COMMIT}\n")

