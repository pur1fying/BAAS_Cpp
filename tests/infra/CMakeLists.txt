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
        PACKAGES
        baas-opencv
        baas-spdlog
        baas-simdutf
)

add_test(
        NAME BAAS_infra_and_config_test
        COMMAND InfraAndConfigTest
)
