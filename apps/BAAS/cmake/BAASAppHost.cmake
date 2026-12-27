include_guard(GLOBAL)

function(_baas_app_host_apply_strict_options target_name)
    set_target_properties(${target_name} PROPERTIES BAAS_STRICT_WARNINGS ON)
    if(COMMAND _baas_apply_strict_compile_options)
        _baas_apply_strict_compile_options(${target_name})
    else()
        target_compile_features(${target_name} PUBLIC cxx_std_20)
        if(MSVC)
            target_compile_options(${target_name} PRIVATE
                    "$<$<C_COMPILER_ID:MSVC>:/utf-8>" "$<$<CXX_COMPILER_ID:MSVC>:/utf-8>"
                    "$<$<C_COMPILER_ID:MSVC>:/MP>" "$<$<CXX_COMPILER_ID:MSVC>:/MP>" /W3)
        else()
            target_compile_options(${target_name} PRIVATE -Wall -Wextra)
        endif()
    endif()
endfunction()

get_filename_component(_baas_app_dir "${CMAKE_CURRENT_LIST_DIR}/.." ABSOLUTE)

# Layer 4: Process host shell, control channel, crash reporting, lock & watchdog.
add_library(BAAS_app_host STATIC
        "${_baas_app_dir}/src/host/HostOsUtil.cpp"
        "${_baas_app_dir}/src/host/BAASNdjsonLineFramer.cpp"
        "${_baas_app_dir}/src/host/BAASControlChannel.cpp"
        "${_baas_app_dir}/src/host/BAASBattleControlToken.cpp"
        "${_baas_app_dir}/src/host/BAASCrashReport.cpp"
        "${_baas_app_dir}/src/host/BAASRuntimeInstanceLock.cpp"
        "${_baas_app_dir}/src/host/BAASProcessControl.cpp"
        "${_baas_app_dir}/src/host/BAASAppHost.cpp"
)
add_library(BAAS::AppHost ALIAS BAAS_app_host)
_baas_app_host_apply_strict_options(BAAS_app_host)
target_include_directories(BAAS_app_host PUBLIC "${_baas_app_dir}/include" "${BAAS_PROJECT_PATH}/include")
target_link_libraries(BAAS_app_host PUBLIC
        BAAS::CoreTypes BAAS::TextUtil BAAS::Logging BAAS::OcrRuntimeSettings)
if(TARGET BAAS::ProcessUtil)
    target_link_libraries(BAAS_app_host PUBLIC BAAS::ProcessUtil)
endif()
if(WIN32)
    target_link_libraries(BAAS_app_host PRIVATE advapi32 bcrypt)
elseif(UNIX AND NOT APPLE)
    find_package(Threads REQUIRED)
    target_link_libraries(BAAS_app_host PRIVATE Threads::Threads)
endif()

if(BUILD_TESTING AND NOT TARGET_OS_NAME STREQUAL "Android")
    add_executable(BAASAppHostTest "${BAAS_PROJECT_PATH}/tests/infra/BAASAppHostTest.cpp")
    _baas_app_host_apply_strict_options(BAASAppHostTest)
    target_link_libraries(BAASAppHostTest PRIVATE BAAS::AppHost)
    set_target_properties(BAASAppHostTest PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/tests/bin")
    add_test(NAME BAAS_app_host_test COMMAND BAASAppHostTest)
    set_tests_properties(BAAS_app_host_test PROPERTIES TIMEOUT 60)
endif()
