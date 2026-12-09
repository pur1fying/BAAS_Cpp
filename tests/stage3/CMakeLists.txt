set(_baas_test_output_dir "${CMAKE_BINARY_DIR}/tests/bin")

add_executable(
        OcrYoloTest
        OcrYoloTest.cpp
)
set_target_properties(
        OcrYoloTest
        PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${_baas_test_output_dir}"
)
if(MSVC)
    target_compile_options(
            OcrYoloTest
            PRIVATE
            "$<$<CXX_COMPILER_ID:MSVC>:/utf-8>"
            /W0
    )
endif()
baas_link_runtime_target(
        OcrYoloTest
        SCOPE PRIVATE
        DESTINATION "${_baas_test_output_dir}"
        LIBRARIES
        BAAS::OcrEngine
        BAAS::YoloEngine
        PACKAGES
        baas-onnxruntime
)
add_test(
        NAME BAAS_ocr_yolo_test
        COMMAND OcrYoloTest
)

add_executable(
        DeviceLayerTest
        DeviceLayerTest.cpp
)
set_target_properties(
        DeviceLayerTest
        PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${_baas_test_output_dir}"
)
if(MSVC)
    target_compile_options(
            DeviceLayerTest
            PRIVATE
            "$<$<CXX_COMPILER_ID:MSVC>:/utf-8>"
            /W0
    )
endif()
baas_link_runtime_target(
        DeviceLayerTest
        SCOPE PRIVATE
        DESTINATION "${_baas_test_output_dir}"
        LIBRARIES
        BAAS::Device
)
add_test(
        NAME BAAS_device_layer_test
        COMMAND DeviceLayerTest
)
