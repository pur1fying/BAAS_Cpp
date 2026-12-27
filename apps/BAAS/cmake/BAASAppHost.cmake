include_guard(GLOBAL)

# Guard directory-level /W0 (present in legacy apps/BAAS/CMakeLists.txt) so strict /W3 targets
# compile with clean /W3 and zero MSVC D9025 override warnings without altering legacy targets.
if(MSVC)
    get_directory_property(_baas_host_dir_opts COMPILE_OPTIONS)
    if(_baas_host_dir_opts)
        set(_baas_host_rewritten_opts)
        set(_baas_host_replaced_w0 FALSE)
        foreach(_opt IN LISTS _baas_host_dir_opts)
            if(_opt STREQUAL "/W0")
                list(APPEND _baas_host_rewritten_opts
                        "$<$<NOT:$<BOOL:$<TARGET_PROPERTY:BAAS_STRICT_WARNINGS>>>:/W0>")
                set(_baas_host_replaced_w0 TRUE)
            else()
                list(APPEND _baas_host_rewritten_opts "${_opt}")
            endif()
        endforeach()
        if(_baas_host_replaced_w0)
            set_directory_properties(PROPERTIES COMPILE_OPTIONS "${_baas_host_rewritten_opts}")
        endif()
    endif()
endif()

function(_baas_app_host_apply_strict_options target_name)
    target_compile_features(${target_name} PUBLIC cxx_std_20)
    set_target_properties(${target_name} PROPERTIES BAAS_STRICT_WARNINGS ON)
    if(MSVC)
        target_compile_options(
                ${target_name}
                PRIVATE
                "$<$<C_COMPILER_ID:MSVC>:/utf-8>"
                "$<$<CXX_COMPILER_ID:MSVC>:/utf-8>"
                "$<$<C_COMPILER_ID:MSVC>:/MP>"
                "$<$<CXX_COMPILER_ID:MSVC>:/MP>"
                /W3
        )
    else()
        target_compile_options(
                ${target_name}
                PRIVATE
                -Wall
                -Wextra
        )
    endif()
endfunction()

# Layer 1: Pure read-only OCR runtime settings loader (zero OpenCV / zero BAAS.h / zero ORT).
add_library(
        BAAS_ocr_runtime_settings
        STATIC
        "${BAAS_PROJECT_PATH}/src/config/BAASOcrRuntimeSettings.cpp"
)
add_library(BAAS::OcrRuntimeSettings ALIAS BAAS_ocr_runtime_settings)
_baas_app_host_apply_strict_options(BAAS_ocr_runtime_settings)
target_include_directories(
        BAAS_ocr_runtime_settings
        PUBLIC
        "${BAAS_PROJECT_PATH}/include"
)
target_link_libraries(
        BAAS_ocr_runtime_settings
        PUBLIC
        BAAS::CoreTypes
        BAAS::TextUtil
        PRIVATE
        BAAS::Logging
)

get_filename_component(_baas_app_dir "${CMAKE_CURRENT_LIST_DIR}/.." ABSOLUTE)

# Layer 4: Process host shell, control channel, crash reporting, lock & watchdog
# (zero OpenCV / zero BAAS.h / zero ORT / zero legacy BAASLogger).
add_library(
        BAAS_app_host
        STATIC
        "${_baas_app_dir}/src/host/BAASIFrameCodec.cpp"
        "${_baas_app_dir}/src/host/BAASControlChannel.cpp"
        "${_baas_app_dir}/src/host/BAASEventPublisher.cpp"
        "${_baas_app_dir}/src/host/BAASBattleControlToken.cpp"
        "${_baas_app_dir}/src/host/BAASCrashReport.cpp"
        "${_baas_app_dir}/src/host/BAASRuntimeInstanceLock.cpp"
        "${_baas_app_dir}/src/host/BAASProcessControl.cpp"
        "${_baas_app_dir}/src/host/BAASAppHost.cpp"
)
add_library(BAAS::AppHost ALIAS BAAS_app_host)
_baas_app_host_apply_strict_options(BAAS_app_host)
target_include_directories(
        BAAS_app_host
        PUBLIC
        "${_baas_app_dir}/include"
        "${BAAS_PROJECT_PATH}/include"
)
target_link_libraries(
        BAAS_app_host
        PUBLIC
        BAAS::CoreTypes
        BAAS::TextUtil
        BAAS::Logging
        BAAS::OcrRuntimeSettings
)
if(WIN32)
    target_link_libraries(BAAS_app_host PRIVATE advapi32 bcrypt)
elseif(UNIX AND NOT APPLE)
    find_package(Threads REQUIRED)
    target_link_libraries(BAAS_app_host PRIVATE Threads::Threads)
endif()

if(BUILD_TESTING AND NOT TARGET_OS_NAME STREQUAL "Android")
    add_executable(
            BAASAppHostTest
            "${BAAS_PROJECT_PATH}/tests/infra/BAASAppHostTest.cpp"
    )
    _baas_app_host_apply_strict_options(BAASAppHostTest)
    target_link_libraries(
            BAASAppHostTest
            PRIVATE
            BAAS::AppHost
    )
    if(WIN32)
        target_link_libraries(BAASAppHostTest PRIVATE advapi32)
    endif()
    set_target_properties(
            BAASAppHostTest
            PROPERTIES
            RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/tests/bin"
    )
    add_test(
            NAME BAAS_app_host_test
            COMMAND BAASAppHostTest
    )
    set_tests_properties(BAAS_app_host_test PROPERTIES TIMEOUT 60)
endif()
