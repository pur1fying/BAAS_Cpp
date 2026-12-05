add_executable(
        ProcedureExecutionTest
        ProcedureExecutionTest.cpp
)

set_target_properties(
        ProcedureExecutionTest
        PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/tests/bin"
)

if(MSVC)
    target_compile_options(
            ProcedureExecutionTest
            PRIVATE
            "$<$<CXX_COMPILER_ID:MSVC>:/utf-8>"
    )
endif()

baas_link_runtime_target(
        ProcedureExecutionTest
        SCOPE PRIVATE
        LIBRARIES
        BAAS::Procedure
        PACKAGES
        baas-opencv
        baas-spdlog
        baas-simdutf
)

add_test(
        NAME BAAS_procedure_execution_test
        COMMAND ProcedureExecutionTest
)
