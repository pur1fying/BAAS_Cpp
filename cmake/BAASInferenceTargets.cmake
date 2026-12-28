include_guard(GLOBAL)

# Layer 1: Shared ONNX Runtime session runner & process-wide Ort::Env.
add_library(
        BAAS_ort_runtime
        STATIC
        "${BAAS_PROJECT_PATH}/src/inference/OrtSessionRunner.cpp"
)
add_library(BAAS::OrtRuntime ALIAS BAAS_ort_runtime)
_baas_apply_strict_compile_options(BAAS_ort_runtime)
target_link_libraries(
        BAAS_ort_runtime
        PUBLIC
        BAAS::ConfigAndResource
        BAAS::ONNXRuntime
)
if(BAAS_APP_USE_CUDA OR BAAS_OCR_SERVER_USE_CUDA)
    target_compile_definitions(
            BAAS_ort_runtime
            PUBLIC
            __CUDA__
    )
    set(_baas_ort_cuda_libs "")
    baas_append_onnxruntime_cuda_provider(
            _baas_ort_cuda_libs
            "CUDA support requires conan install with -o \"&:onnxruntime_use_cuda=True\""
    )
    target_link_libraries(
            BAAS_ort_runtime
            PUBLIC
            ${_baas_ort_cuda_libs}
    )
endif()

# Layer 1: Thread-safe OCR engine & deduplicated model caches (zero Device / Feature / BAAS.h).
set(_baas_ocr_strict_sources
        "${BAAS_PROJECT_PATH}/src/ocr/BAASOCR.cpp"
        "${BAAS_PROJECT_PATH}/src/ocr/CrnnNet.cpp"
        "${BAAS_PROJECT_PATH}/src/ocr/DbNet.cpp"
        "${BAAS_PROJECT_PATH}/src/ocr/OcrLite.cpp"
        "${BAAS_PROJECT_PATH}/src/ocr/OcrUtils.cpp"
)
add_library(
        BAAS_ocr_engine
        STATIC
        ${_baas_ocr_strict_sources}
        "${BAAS_PROJECT_PATH}/src/ocr/clipper.cpp"
)
add_library(BAAS::OcrEngine ALIAS BAAS_ocr_engine)
target_compile_features(BAAS_ocr_engine PUBLIC cxx_std_20)
if(MSVC)
    target_compile_options(
            BAAS_ocr_engine
            PRIVATE
            "$<$<C_COMPILER_ID:MSVC>:/utf-8>"
            "$<$<CXX_COMPILER_ID:MSVC>:/utf-8>"
            "$<$<C_COMPILER_ID:MSVC>:/MP>"
            "$<$<CXX_COMPILER_ID:MSVC>:/MP>"
    )
    set_source_files_properties(
            ${_baas_ocr_strict_sources}
            PROPERTIES
            COMPILE_OPTIONS "/W3"
    )
    set_source_files_properties(
            "${BAAS_PROJECT_PATH}/src/ocr/clipper.cpp"
            PROPERTIES
            COMPILE_OPTIONS "/W0"
    )
else()
    set_source_files_properties(
            ${_baas_ocr_strict_sources}
            PROPERTIES
            COMPILE_OPTIONS "-Wall;-Wextra"
    )
    # GCC ignores STDC FP_CONTRACT; keep normalize_ocr_input two-rounding bit-exact on every compiler.
    set_source_files_properties(
            "${BAAS_PROJECT_PATH}/src/ocr/OcrUtils.cpp"
            PROPERTIES
            COMPILE_OPTIONS "-Wall;-Wextra;-ffp-contract=off"
    )
    set_source_files_properties(
            "${BAAS_PROJECT_PATH}/src/ocr/clipper.cpp"
            PROPERTIES
            COMPILE_OPTIONS "-w"
    )
endif()
target_link_libraries(
        BAAS_ocr_engine
        PUBLIC
        BAAS::OrtRuntime
)

if(BUILD_APP_BAAS OR BUILD_TESTING OR BUILD_BAAS_BENCHMARKS)
    # Layer 1: YOLOv8 detector composing OrtSessionRunner (zero BAAS.h).
    add_library(
            BAAS_yolo_engine
            STATIC
            "${BAAS_PROJECT_PATH}/src/yolo/BAAS_yolo.cpp"
    )
    add_library(BAAS::YoloEngine ALIAS BAAS_yolo_engine)
    _baas_apply_strict_compile_options(BAAS_yolo_engine)
    target_link_libraries(
            BAAS_yolo_engine
            PUBLIC
            BAAS::OrtRuntime
    )
endif()
