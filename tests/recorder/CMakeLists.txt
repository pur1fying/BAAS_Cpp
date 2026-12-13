set(_baas_test_output_dir "${CMAKE_BINARY_DIR}/tests/bin")

add_executable(
        BattleRecorderTest
        BattleRecorderTest.cpp
)
set_target_properties(
        BattleRecorderTest
        PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${_baas_test_output_dir}"
)
target_compile_features(BattleRecorderTest PRIVATE cxx_std_20)
if(MSVC)
    target_compile_options(
            BattleRecorderTest
            PRIVATE
            "$<$<CXX_COMPILER_ID:MSVC>:/utf-8>"
            /MP
    )
endif()
baas_link_runtime_target(
        BattleRecorderTest
        SCOPE PRIVATE
        DESTINATION "${_baas_test_output_dir}"
        LIBRARIES
        BAAS::BattleRecorder
        BAAS::Device
)
add_test(
        NAME BAAS_battle_recorder_test
        COMMAND BattleRecorderTest
)
