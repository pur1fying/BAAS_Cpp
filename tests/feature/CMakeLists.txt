add_executable(
        FeatureComparisonTest
        FeatureComparisonTest.cpp
)

set_target_properties(
        FeatureComparisonTest
        PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/tests/bin"
)

if(MSVC)
    target_compile_options(
            FeatureComparisonTest
            PRIVATE
            "$<$<CXX_COMPILER_ID:MSVC>:/utf-8>"
    )
endif()

baas_link_runtime_target(
        FeatureComparisonTest
        SCOPE PRIVATE
        LIBRARIES
        BAAS::Feature
        PACKAGES
        baas-opencv
        baas-spdlog
        baas-simdutf
)

add_test(
        NAME BAAS_feature_comparison_test
        COMMAND FeatureComparisonTest
)
