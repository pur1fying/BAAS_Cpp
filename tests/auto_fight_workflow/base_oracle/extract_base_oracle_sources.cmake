if(NOT DEFINED REPOSITORY_ROOT OR NOT DEFINED OUTPUT_ROOT)
    message(FATAL_ERROR "REPOSITORY_ROOT and OUTPUT_ROOT are required")
endif()

set(BASE_COMMIT "386f4379dfd191c34b14af67c4c5e177dd7a96d2")
set(BASE_FILES
    apps/BAAS/include/module/auto_fight/actions/auto_fight_act.h
    apps/BAAS/include/module/auto_fight/actions/base_handler.h
    apps/BAAS/include/module/auto_fight/actions/acc_handler.h
    apps/BAAS/include/module/auto_fight/actions/auto_handler.h
    apps/BAAS/include/module/auto_fight/actions/restart_handler.h
    apps/BAAS/include/module/auto_fight/actions/skip_ani_handler.h
    apps/BAAS/include/module/auto_fight/actions/skill_handler.h
    apps/BAAS/include/module/auto_fight/constants.h
    apps/BAAS/src/module/auto_fight/actions/auto_fight_act.cpp
    apps/BAAS/src/module/auto_fight/actions/base_handler.cpp
    apps/BAAS/src/module/auto_fight/actions/acc_handler.cpp
    apps/BAAS/src/module/auto_fight/actions/auto_handler.cpp
    apps/BAAS/src/module/auto_fight/actions/restart_handler.cpp
    apps/BAAS/src/module/auto_fight/actions/skip_ani_handler.cpp
    apps/BAAS/src/module/auto_fight/actions/skill_handler.cpp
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

file(WRITE "${OUTPUT_ROOT}/base-source.stamp" "${BASE_COMMIT}\n")
