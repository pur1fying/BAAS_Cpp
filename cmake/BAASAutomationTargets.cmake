include_guard(GLOBAL)

# Layer 2: Stateless image/RGB feature recognition & per-session FeatureCache (zero BAAS.h).
add_library(
        BAAS_feature
        STATIC
        "${BAAS_PROJECT_PATH}/src/feature/BAASFeature.cpp"
        "${BAAS_PROJECT_PATH}/src/feature/BaseFeature.cpp"
        "${BAAS_PROJECT_PATH}/src/feature/FeatureCache.cpp"
        "${BAAS_PROJECT_PATH}/src/feature/FilterRGBMatchTemplateFeature.cpp"
        "${BAAS_PROJECT_PATH}/src/feature/JudgePointRGBRangeFeature.cpp"
        "${BAAS_PROJECT_PATH}/src/feature/MatchTemplateFeature.cpp"
)
add_library(BAAS::Feature ALIAS BAAS_feature)
target_compile_features(BAAS_feature PUBLIC cxx_std_20)
if(MSVC)
    target_compile_options(
            BAAS_feature
            PRIVATE
            "$<$<CXX_COMPILER_ID:MSVC>:/utf-8>"
            "$<$<CXX_COMPILER_ID:MSVC>:/MP>"
            /W0
    )
endif()
target_link_libraries(
        BAAS_feature
        PUBLIC
        BAAS::ConfigAndResource
)

# Layer 2: Stateless UI procedures & ProcedureContext contract (zero BAAS.h).
add_library(
        BAAS_procedure
        STATIC
        "${BAAS_PROJECT_PATH}/src/procedure/BAASProcedure.cpp"
        "${BAAS_PROJECT_PATH}/src/procedure/BaseProcedure.cpp"
        "${BAAS_PROJECT_PATH}/src/procedure/AppearThenClickProcedure.cpp"
)
add_library(BAAS::Procedure ALIAS BAAS_procedure)
target_compile_features(BAAS_procedure PUBLIC cxx_std_20)
if(MSVC)
    target_compile_options(
            BAAS_procedure
            PRIVATE
            "$<$<CXX_COMPILER_ID:MSVC>:/utf-8>"
            "$<$<CXX_COMPILER_ID:MSVC>:/MP>"
            /W0
    )
endif()
target_link_libraries(
        BAAS_procedure
        PUBLIC
        BAAS::Feature
)
