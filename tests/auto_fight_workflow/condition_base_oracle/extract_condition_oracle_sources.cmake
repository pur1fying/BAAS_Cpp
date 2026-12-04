if(NOT DEFINED REPOSITORY_ROOT OR NOT DEFINED OUTPUT_ROOT)
    message(FATAL_ERROR "REPOSITORY_ROOT and OUTPUT_ROOT are required")
endif()

set(BASE_COMMIT "167c4e59b21d65cd480fa205d4f9fd124ca8d36c")
set(BASE_FILES
    apps/BAAS/include/module/auto_fight/conditions/AndCombinedCondition.h
    apps/BAAS/include/module/auto_fight/conditions/BaseCondition.h
    apps/BAAS/include/module/auto_fight/conditions/BattleTimeCondition.h
    apps/BAAS/include/module/auto_fight/conditions/BossHealthCondition.h
    apps/BAAS/include/module/auto_fight/conditions/CostCondition.h
    apps/BAAS/include/module/auto_fight/conditions/OrCombinedCondition.h
    apps/BAAS/include/module/auto_fight/conditions/SkillNameCondition.h
    apps/BAAS/include/module/auto_fight/constants.h
    apps/BAAS/src/module/auto_fight/auto_fight.cpp
    apps/BAAS/src/module/auto_fight/conditions/AndCombinedCondition.cpp
    apps/BAAS/src/module/auto_fight/conditions/BaseCondition.cpp
    apps/BAAS/src/module/auto_fight/conditions/BattleTimeCondition.cpp
    apps/BAAS/src/module/auto_fight/conditions/BossHealthCondition.cpp
    apps/BAAS/src/module/auto_fight/conditions/CostCondition.cpp
    apps/BAAS/src/module/auto_fight/conditions/OrCombinedCondition.cpp
    apps/BAAS/src/module/auto_fight/conditions/SkillNameCondition.cpp
    apps/BAAS/src/module/auto_fight/constants.cpp
)

foreach(BASE_FILE IN LISTS BASE_FILES)
    get_filename_component(BASE_DIRECTORY "${OUTPUT_ROOT}/${BASE_FILE}" DIRECTORY)
    file(MAKE_DIRECTORY "${BASE_DIRECTORY}")
    execute_process(
        COMMAND git -C "${REPOSITORY_ROOT}" show "${BASE_COMMIT}:${BASE_FILE}"
        OUTPUT_FILE "${OUTPUT_ROOT}/${BASE_FILE}"
        RESULT_VARIABLE GIT_RESULT
        ERROR_VARIABLE GIT_ERROR
    )
    if(NOT GIT_RESULT EQUAL 0)
        message(FATAL_ERROR "Failed to extract ${BASE_FILE}: ${GIT_ERROR}")
    endif()
endforeach()

file(READ "${OUTPUT_ROOT}/apps/BAAS/src/module/auto_fight/auto_fight.cpp" AUTO_FIGHT_SOURCE)

function(APPEND_SLICE OUTPUT_PATH START_MARKER END_MARKER)
    string(FIND "${AUTO_FIGHT_SOURCE}" "${START_MARKER}" START_INDEX)
    string(FIND "${AUTO_FIGHT_SOURCE}" "${END_MARKER}" END_INDEX)
    if(START_INDEX LESS 0 OR END_INDEX LESS 0 OR NOT START_INDEX LESS END_INDEX)
        message(FATAL_ERROR "Unable to extract condition slice ${START_MARKER} -> ${END_MARKER}")
    endif()
    math(EXPR SLICE_LENGTH "${END_INDEX} - ${START_INDEX}")
    string(SUBSTRING "${AUTO_FIGHT_SOURCE}" ${START_INDEX} ${SLICE_LENGTH} SOURCE_SLICE)
    file(APPEND "${OUTPUT_PATH}" "${SOURCE_SLICE}\n")
endfunction()

set(DISPATCH_SOURCE "${OUTPUT_ROOT}/condition_dispatch.cpp")
file(WRITE "${DISPATCH_SOURCE}" "#include \"condition_dispatch_shim.h\"\n\nBAAS_NAMESPACE_BEGIN\n\n")
APPEND_SLICE("${DISPATCH_SOURCE}" "void AutoFight::_condition_pre_check()" "void AutoFight::display_all_cond_info()")
APPEND_SLICE("${DISPATCH_SOURCE}" "std::optional<bool> AutoFight::_recursive_cond_j" "void AutoFight::_state_set_d_update_flags()")
APPEND_SLICE("${DISPATCH_SOURCE}" "bool AutoFight::_recursive_check_cond_timeout" "void AutoFight::_state_update_cond_j_loop_start_t()")
APPEND_SLICE("${DISPATCH_SOURCE}" "void AutoFight::_recursive_set_d_update_flags" "void AutoFight::_wait_d_update_running_thread_end()")
file(APPEND "${DISPATCH_SOURCE}" "\nBAAS_NAMESPACE_END\n")
file(WRITE "${OUTPUT_ROOT}/base-source.stamp" "${BASE_COMMIT}\n")
