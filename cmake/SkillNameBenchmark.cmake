include_guard(GLOBAL)

if(NOT BUILD_BAAS_BENCHMARKS)
    return()
endif()

if(NOT TARGET BAAS::benchmark)
    message(FATAL_ERROR "BAAS::benchmark package was not found. Run conan install with -o \"&:use_benchmark=True\"")
endif()

set(
        BAAS_SKILL_NAME_BENCHMARK_SOURCES
        "${CMAKE_CURRENT_LIST_DIR}/../apps/benchmarks/skill_name/SkillMatchCandidates.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/../apps/benchmarks/skill_name/baas_skill_name_benchmark.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/../apps/BAAS/src/module/auto_fight/screenshot_data/BaseDataUpdater.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/../apps/BAAS/src/module/auto_fight/screenshot_data/SkillNameUpdater.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/../apps/BAAS/src/module/auto_fight/screenshot_data/ZnccTemplateMatcher.cpp"
)

set(BAAS_SKILL_NAME_HAS_AVX2_TU OFF)
if(CMAKE_SYSTEM_PROCESSOR MATCHES "AMD64|x86_64|x64|i[3-6]86")
    set(BAAS_SKILL_NAME_HAS_AVX2_TU ON)
    set(
            BAAS_SKILL_NAME_AVX2_SOURCE
            "${CMAKE_CURRENT_LIST_DIR}/../apps/benchmarks/skill_name/SkillMatchSimdAvx2.cpp"
    )
    list(APPEND BAAS_SKILL_NAME_BENCHMARK_SOURCES "${BAAS_SKILL_NAME_AVX2_SOURCE}")
    if(MSVC)
        set_source_files_properties(
                "${BAAS_SKILL_NAME_AVX2_SOURCE}"
                PROPERTIES
                COMPILE_OPTIONS "/arch:AVX2"
        )
    else()
        set_source_files_properties(
                "${BAAS_SKILL_NAME_AVX2_SOURCE}"
                PROPERTIES
                COMPILE_OPTIONS "-mavx2;-mfma"
        )
    endif()
endif()

add_executable(
        baas_skill_name_benchmark
        ${BAAS_SKILL_NAME_BENCHMARK_SOURCES}
)

target_compile_features(baas_skill_name_benchmark PRIVATE cxx_std_20)

if(BAAS_SKILL_NAME_HAS_AVX2_TU)
    target_compile_definitions(
            baas_skill_name_benchmark
            PRIVATE
            BAAS_SKILL_BENCH_HAS_AVX2=1
    )
endif()

if(MSVC)
    target_compile_options(
            baas_skill_name_benchmark
            PRIVATE
            /utf-8
            /MP
    )
endif()

target_include_directories(
        baas_skill_name_benchmark
        PRIVATE
        "${BAAS_PROJECT_PATH}/include"
        "${BAAS_PROJECT_PATH}/apps/BAAS/include"
        "${BAAS_PROJECT_PATH}/apps/benchmarks/skill_name"
        "${CMAKE_BINARY_DIR}"
)

baas_link_runtime_target(
        baas_skill_name_benchmark
        SCOPE PRIVATE
        LIBRARIES
        BAAS::Feature
        BAAS::benchmark
        PACKAGES
        baas-opencv
        baas-simdutf
        baas-benchmark
)
