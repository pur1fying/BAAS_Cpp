include_guard(GLOBAL)

if(NOT BUILD_BAAS_BENCHMARKS)
    return()
endif()

if(NOT TARGET BAAS::benchmark)
    message(FATAL_ERROR "BAAS::benchmark package was not found. Run conan install with -o \"&:use_benchmark=True\"")
endif()

add_executable(
        baas_inference_benchmark
        "${CMAKE_CURRENT_LIST_DIR}/../apps/benchmarks/inference/baas_inference_benchmark.cpp"
)
_baas_apply_strict_compile_options(baas_inference_benchmark)
target_compile_definitions(
        baas_inference_benchmark
        PRIVATE
        BAAS_BENCHMARK_REVISION="${GIT_COMMIT_HASH}"
)
baas_link_runtime_target(
        baas_inference_benchmark
        SCOPE PRIVATE
        LIBRARIES
        BAAS::OcrEngine
        BAAS::YoloEngine
        BAAS::benchmark
        PACKAGES
        baas-onnxruntime
        baas-benchmark
)
