add_executable(
        InfraAndConfigTest
        InfraAndConfigTest.cpp
)

set_target_properties(
        InfraAndConfigTest
        PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/tests/bin"
)

if(MSVC)
    target_compile_options(
            InfraAndConfigTest
            PRIVATE
            "$<$<CXX_COMPILER_ID:MSVC>:/utf-8>"
    )
endif()

baas_link_runtime_target(
        InfraAndConfigTest
        SCOPE PRIVATE
        LIBRARIES
        BAAS::ConfigAndResource
        BAAS::Ipc
)

add_test(
        NAME BAAS_infra_and_config_test
        COMMAND InfraAndConfigTest
)

function(_baas_register_strict_infra_test target_name test_name source_file)
    add_executable(${target_name} ${source_file})
    set_target_properties(
            ${target_name}
            PROPERTIES
            RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/tests/bin"
    )
    target_compile_features(${target_name} PRIVATE cxx_std_20)
    if(MSVC)
        target_compile_options(
                ${target_name}
                PRIVATE
                "$<$<CXX_COMPILER_ID:MSVC>:/utf-8>"
                "$<$<CXX_COMPILER_ID:MSVC>:/MP>"
                /W3
        )
    else()
        target_compile_options(${target_name} PRIVATE -Wall -Wextra)
    endif()
    target_link_libraries(${target_name} PRIVATE ${ARGN})
    add_test(NAME ${test_name} COMMAND ${target_name})
endfunction()

_baas_register_strict_infra_test(
        BAASTextUtilTest
        BAAS_text_util_test
        BAASTextUtilTest.cpp
        BAAS::TextUtil
)

_baas_register_strict_infra_test(
        BAASLoggingTest
        BAAS_logging_test
        BAASLoggingTest.cpp
        BAAS::Logging
)
target_sources(BAASLoggingTest PRIVATE BAASLoggingWinMacroCheck.cpp)

_baas_register_strict_infra_test(
        BAASSystemUtilTest
        BAAS_system_util_test
        BAASSystemUtilTest.cpp
        BAAS::ProcessUtil
)
if(WIN32)
    target_link_libraries(BAASSystemUtilTest PRIVATE shell32)
endif()
