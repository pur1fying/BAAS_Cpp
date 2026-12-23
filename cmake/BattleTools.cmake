include_guard(GLOBAL)

if(NOT BUILD_BAAS_TOOLS AND NOT (BUILD_TESTING AND NOT TARGET_OS_NAME STREQUAL "Android"))
    return()
endif()

set(_baas_battle_recorder_sources
        "${BAAS_PROJECT_PATH}/apps/tools/battle_recorder/src/AsyncPngWriter.cpp"
        "${BAAS_PROJECT_PATH}/apps/tools/battle_recorder/src/TimelineJournal.cpp"
        "${BAAS_PROJECT_PATH}/apps/tools/battle_recorder/src/BattleFrameRecorder.cpp"
)

if(BUILD_BAAS_TOOLS)
    get_property(_baas_protobuf_bin_dirs GLOBAL PROPERTY BAAS_PROTOBUF_BIN_DIRS)
    find_program(
            BAAS_PROTOC_EXECUTABLE
            NAMES protoc
            PATHS ${_baas_protobuf_bin_dirs}
            NO_DEFAULT_PATH
            REQUIRED
    )

    set(_baas_proto_dir "${BAAS_PROJECT_PATH}/apps/tools/battle_recorder/proto")
    set(_baas_proto_file "${_baas_proto_dir}/baas_battle_recording.proto")
    set(_baas_proto_gen_dir "${CMAKE_BINARY_DIR}/generated/battle_recorder")
    set(_baas_proto_pb_h "${_baas_proto_gen_dir}/baas_battle_recording.pb.h")
    set(_baas_proto_pb_cc "${_baas_proto_gen_dir}/baas_battle_recording.pb.cc")
    set(_baas_proto_pb_py "${_baas_proto_gen_dir}/baas_battle_recording_pb2.py")

    add_custom_command(
            OUTPUT "${_baas_proto_pb_h}" "${_baas_proto_pb_cc}" "${_baas_proto_pb_py}"
            COMMAND ${CMAKE_COMMAND} -E make_directory "${_baas_proto_gen_dir}"
            COMMAND "${BAAS_PROTOC_EXECUTABLE}"
                    "-I${_baas_proto_dir}"
                    "--cpp_out=${_baas_proto_gen_dir}"
                    "--python_out=${_baas_proto_gen_dir}"
                    "${_baas_proto_file}"
            DEPENDS "${_baas_proto_file}"
            COMMENT "Generating C++ and Python protobuf sources for baas_battle_recording.proto"
            VERBATIM
    )

    list(APPEND _baas_battle_recorder_sources
            "${BAAS_PROJECT_PATH}/apps/tools/battle_recorder/src/Ros2CdrEncoder.cpp"
            "${BAAS_PROJECT_PATH}/apps/tools/battle_recorder/src/McapRos2Writer.cpp"
            "${BAAS_PROJECT_PATH}/apps/tools/battle_recorder/src/McapDatasetTools.cpp"
            "${_baas_proto_pb_cc}"
    )
endif()

add_library(
        BAAS_battle_recorder
        STATIC
        ${_baas_battle_recorder_sources}
)
add_library(BAAS::BattleRecorder ALIAS BAAS_battle_recorder)
target_compile_features(BAAS_battle_recorder PUBLIC cxx_std_20)
if(MSVC)
    target_compile_options(
            BAAS_battle_recorder
            PRIVATE
            /utf-8
            /MP
    )
endif()
target_include_directories(
        BAAS_battle_recorder
        PUBLIC
        "${BAAS_PROJECT_PATH}/apps/tools/battle_recorder/include"
        "${BAAS_PROJECT_PATH}/include"
)
target_link_libraries(
        BAAS_battle_recorder
        PUBLIC
        BAAS::Device
)

if(NOT BUILD_BAAS_TOOLS)
    return()
endif()

target_compile_definitions(
        BAAS_battle_recorder
        PUBLIC
        BAAS_ENABLE_MCAP_RECORDER=1
)
target_include_directories(
        BAAS_battle_recorder
        PUBLIC
        "${_baas_proto_gen_dir}"
)
target_link_libraries(
        BAAS_battle_recorder
        PUBLIC
        BAAS::MCAP
        BAAS::Protobuf
)

set(_baas_tool_packages baas-opencv baas-spdlog baas-simdutf)
if(TARGET BAAS::FFmpeg)
    list(APPEND _baas_tool_packages baas-ffmpeg)
endif()

add_executable(
        baas_screenshot_bench
        "${BAAS_PROJECT_PATH}/apps/tools/battle_recorder/baas_screenshot_bench.cpp"
)
target_compile_features(baas_screenshot_bench PRIVATE cxx_std_20)
if(MSVC)
    target_compile_options(baas_screenshot_bench PRIVATE /utf-8 /MP)
endif()
target_include_directories(
        baas_screenshot_bench
        PRIVATE
        "${BAAS_PROJECT_PATH}/include"
        "${BAAS_PROJECT_PATH}/apps/tools/battle_recorder/include"
        "${CMAKE_BINARY_DIR}"
)
baas_link_runtime_target(
        baas_screenshot_bench
        SCOPE PRIVATE
        LIBRARIES
        BAAS::BattleRecorder
        BAAS::Device
        PACKAGES
        ${_baas_tool_packages}
)

add_executable(
        baas_battle_collector
        "${BAAS_PROJECT_PATH}/apps/tools/battle_recorder/baas_battle_collector.cpp"
)
target_compile_features(baas_battle_collector PRIVATE cxx_std_20)
if(MSVC)
    target_compile_options(baas_battle_collector PRIVATE /utf-8 /MP)
endif()
target_include_directories(
        baas_battle_collector
        PRIVATE
        "${BAAS_PROJECT_PATH}/include"
        "${BAAS_PROJECT_PATH}/apps/tools/battle_recorder/include"
        "${CMAKE_BINARY_DIR}"
)
baas_link_runtime_target(
        baas_battle_collector
        SCOPE PRIVATE
        LIBRARIES
        BAAS::BattleRecorder
        BAAS::Device
        PACKAGES
        ${_baas_tool_packages}
)

set(_baas_tool_test_output_dir "${CMAKE_BINARY_DIR}/tests/bin")

add_executable(
        McapRecorderTest
        "${BAAS_PROJECT_PATH}/tests/recorder/McapRecorderTest.cpp"
)
set_target_properties(
        McapRecorderTest
        PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${_baas_tool_test_output_dir}"
)
target_compile_features(McapRecorderTest PRIVATE cxx_std_20)
if(MSVC)
    target_compile_options(McapRecorderTest PRIVATE /utf-8 /MP)
endif()
baas_link_runtime_target(
        McapRecorderTest
        SCOPE PRIVATE
        DESTINATION "${_baas_tool_test_output_dir}"
        LIBRARIES
        BAAS::BattleRecorder
        BAAS::Device
        PACKAGES
        ${_baas_tool_packages}
)
add_test(
        NAME BAAS_mcap_recorder_test
        COMMAND McapRecorderTest
)
