include_guard(GLOBAL)

if(NOT BUILD_BAAS_BENCHMARKS)
    return()
endif()

if(NOT TARGET BAAS::benchmark)
    message(FATAL_ERROR "BAAS::benchmark package was not found. Run conan install with -o \"&:use_benchmark=True\"")
endif()

add_executable(
        baas_nemu_convert_benchmark
        "${CMAKE_CURRENT_LIST_DIR}/../apps/benchmarks/nemu/baas_nemu_convert_benchmark.cpp"
)

target_compile_features(baas_nemu_convert_benchmark PRIVATE cxx_std_20)

if(MSVC)
    target_compile_options(
            baas_nemu_convert_benchmark
            PRIVATE
            /utf-8
            /MP
    )
endif()

target_include_directories(
        baas_nemu_convert_benchmark
        PRIVATE
        "${BAAS_PROJECT_PATH}/include"
        "${CMAKE_BINARY_DIR}"
)

baas_link_runtime_target(
        baas_nemu_convert_benchmark
        SCOPE PRIVATE
        LIBRARIES
        BAAS::Device
        BAAS::Feature
        BAAS::benchmark
        PACKAGES
        baas-opencv
        baas-spdlog
        baas-simdutf
        baas-benchmark
)
