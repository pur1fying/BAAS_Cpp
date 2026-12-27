include_guard(GLOBAL)

set(
        BAAS_CLI_CORE_SOURCES
        "${CMAKE_CURRENT_LIST_DIR}/../src/cli/BAASCliLexer.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/../src/cli/BAASCliLegacyShim.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/../src/cli/BAASCliHelpFormatter.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/../src/cli/BAASCliArgs.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/../src/cli/BAASCliCore.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/../src/cli/BAASCliRegistry.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/../src/cli/BAASVersionCommand.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/../src/cli/BAASInfoCommand.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/../src/cli/BAASCheckCommand.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/../src/cli/BAASFightCommand.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/../src/cli/BAASOcrCommand.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/../src/cli/BAASMcpCommand.cpp"
)

add_library(BAAS_cli_core STATIC ${BAAS_CLI_CORE_SOURCES})
add_library(BAAS::CliCore ALIAS BAAS_cli_core)

target_compile_features(BAAS_cli_core PUBLIC cxx_std_20)
set_target_properties(BAAS_cli_core PROPERTIES BAAS_STRICT_WARNINGS ON)
if(MSVC)
    target_compile_options(
            BAAS_cli_core
            PRIVATE
            "$<$<C_COMPILER_ID:MSVC>:/utf-8>"
            "$<$<CXX_COMPILER_ID:MSVC>:/utf-8>"
            "$<$<C_COMPILER_ID:MSVC>:/MP>"
            "$<$<CXX_COMPILER_ID:MSVC>:/MP>"
            /W3
    )
else()
    target_compile_options(BAAS_cli_core PRIVATE -Wall -Wextra)
endif()

target_include_directories(
        BAAS_cli_core
        PUBLIC
        "${CMAKE_CURRENT_LIST_DIR}/../include"
        "${BAAS_PROJECT_PATH}/include"
        PRIVATE
        "${CMAKE_BINARY_DIR}"
)

if(TARGET BAAS::CoreTypes)
    target_link_libraries(
            BAAS_cli_core
            PUBLIC
            BAAS::CoreTypes
    )
else()
    target_link_libraries(
            BAAS_cli_core
            PUBLIC
            BAAS::nlohmann_json
    )
    get_target_property(_baas_cli_json_includes BAAS::nlohmann_json INTERFACE_INCLUDE_DIRECTORIES)
    if(_baas_cli_json_includes)
        string(REPLACE "$<CONFIG:Release>" "$<CONFIG:Debug>" _baas_cli_json_debug_includes "${_baas_cli_json_includes}")
        target_include_directories(BAAS_cli_core SYSTEM PUBLIC ${_baas_cli_json_includes} ${_baas_cli_json_debug_includes})
    endif()
endif()

if(WIN32)
    target_link_libraries(BAAS_cli_core PRIVATE shell32)
endif()

if(TARGET BAAS::FFmpeg)
    target_compile_definitions(BAAS_cli_core PUBLIC BAAS_CLI_HAS_SCRCPY=1)
else()
    target_compile_definitions(BAAS_cli_core PUBLIC BAAS_CLI_HAS_SCRCPY=0)
endif()

if(BAAS_APP_USE_CUDA)
    target_compile_definitions(BAAS_cli_core PUBLIC BAAS_CLI_HAS_CUDA=1)
else()
    target_compile_definitions(BAAS_cli_core PUBLIC BAAS_CLI_HAS_CUDA=0)
endif()

if(EXISTS "${CMAKE_BINARY_DIR}/BAAS_version.h")
    set_property(
            SOURCE
            "${CMAKE_CURRENT_LIST_DIR}/../src/cli/BAASVersionCommand.cpp"
            "${CMAKE_CURRENT_LIST_DIR}/../src/cli/BAASInfoCommand.cpp"
            APPEND PROPERTY OBJECT_DEPENDS "${CMAKE_BINARY_DIR}/BAAS_version.h"
    )
endif()

if(BUILD_TESTING AND NOT TARGET_OS_NAME STREQUAL "Android")
    add_executable(
            BAASCliCoreTest
            "${BAAS_PROJECT_PATH}/tests/infra/BAASCliCoreTest.cpp"
    )
    set_target_properties(
            BAASCliCoreTest
            PROPERTIES
            BAAS_STRICT_WARNINGS ON
            RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/tests/bin"
    )
    target_compile_features(BAASCliCoreTest PRIVATE cxx_std_20)
    if(MSVC)
        target_compile_options(
                BAASCliCoreTest
                PRIVATE
                "$<$<CXX_COMPILER_ID:MSVC>:/utf-8>"
                "$<$<CXX_COMPILER_ID:MSVC>:/MP>"
                /W3
        )
    else()
        target_compile_options(BAASCliCoreTest PRIVATE -Wall -Wextra)
    endif()
    target_link_libraries(BAASCliCoreTest PRIVATE BAAS::CliCore)
    add_test(NAME BAAS_cli_core_test COMMAND BAASCliCoreTest)
endif()
