# Portable Pure Authoring (shared by WASM and Native) + Native Sandbox/DraftStore.
set(BAAS_WORKFLOW_AUTHORING_PURE_SOURCES
        "${BAAS_PROJECT_PATH}/apps/BAAS/src/module/auto_fight/workflow/AuthoringHash.cpp"
        "${BAAS_PROJECT_PATH}/apps/BAAS/src/module/auto_fight/workflow/Definition.cpp"
        "${BAAS_PROJECT_PATH}/apps/BAAS/src/module/auto_fight/workflow/RuleCatalog.cpp"
        "${BAAS_PROJECT_PATH}/apps/BAAS/src/module/auto_fight/workflow/SchemaService.cpp"
        "${BAAS_PROJECT_PATH}/apps/BAAS/src/module/auto_fight/authoring/OperationCodec.cpp"
        "${BAAS_PROJECT_PATH}/apps/BAAS/src/module/auto_fight/authoring/EditableWorkflow.cpp"
        "${BAAS_PROJECT_PATH}/apps/BAAS/src/module/auto_fight/authoring/DomainDiff.cpp"
        "${BAAS_PROJECT_PATH}/apps/BAAS/src/module/auto_fight/authoring/BatchExecutor.cpp"
        "${BAAS_PROJECT_PATH}/apps/BAAS/src/module/auto_fight/authoring/AuthoringService.cpp"
)

add_library(BAAS_auto_fight_authoring_pure STATIC ${BAAS_WORKFLOW_AUTHORING_PURE_SOURCES})
add_library(BAAS::AutoFightAuthoringPure ALIAS BAAS_auto_fight_authoring_pure)
target_compile_features(BAAS_auto_fight_authoring_pure PUBLIC cxx_std_20)
target_include_directories(BAAS_auto_fight_authoring_pure PUBLIC
        "${BAAS_PROJECT_PATH}/apps/BAAS/include"
        "${BAAS_PROJECT_PATH}/include")
target_link_libraries(BAAS_auto_fight_authoring_pure PUBLIC BAAS::AutoFightWorkflowCore)
if(MSVC)
    target_compile_options(BAAS_auto_fight_authoring_pure PUBLIC /utf-8)
endif()

if(NOT CMAKE_SYSTEM_NAME STREQUAL "Emscripten")
    set(BAAS_WORKFLOW_AUTHORING_NATIVE_SOURCES
            "${BAAS_PROJECT_PATH}/apps/BAAS/src/module/auto_fight/authoring/PathPolicy.cpp"
            "${BAAS_PROJECT_PATH}/apps/BAAS/src/module/auto_fight/authoring/AtomicReplaceWindows.cpp"
            "${BAAS_PROJECT_PATH}/apps/BAAS/src/module/auto_fight/authoring/AtomicReplacePosix.cpp"
            "${BAAS_PROJECT_PATH}/apps/BAAS/src/module/auto_fight/authoring/RecoveryStore.cpp"
            "${BAAS_PROJECT_PATH}/apps/BAAS/src/module/auto_fight/authoring/DraftStore.cpp"
            "${BAAS_PROJECT_PATH}/apps/BAAS/src/module/auto_fight/authoring/FileCommitter.cpp"
    )
    add_library(BAAS_auto_fight_authoring_native STATIC ${BAAS_WORKFLOW_AUTHORING_NATIVE_SOURCES})
    add_library(BAAS::AutoFightAuthoringNative ALIAS BAAS_auto_fight_authoring_native)
    target_compile_features(BAAS_auto_fight_authoring_native PUBLIC cxx_std_20)
    target_link_libraries(BAAS_auto_fight_authoring_native PUBLIC
            BAAS::AutoFightAuthoringPure
            BAAS::AutoFightWorkflowNative
            $<$<BOOL:${WIN32}>:bcrypt>)
    if(MSVC)
        target_compile_options(BAAS_auto_fight_authoring_native PUBLIC /utf-8)
    endif()

    if(BUILD_TESTING AND NOT TARGET_OS_NAME STREQUAL "Android")
        add_executable(BAAS_workflow_authoring_test
                "${BAAS_PROJECT_PATH}/tests/auto_fight_workflow/native/WorkflowAuthoringTest.cpp"
                "${BAAS_PROJECT_PATH}/apps/BAAS/wasm/baas_afw_wasm.cpp")
        target_include_directories(BAAS_workflow_authoring_test PRIVATE
                "${BAAS_PROJECT_PATH}/apps/BAAS/wasm")
        target_link_libraries(BAAS_workflow_authoring_test PRIVATE
                BAAS::AutoFightAuthoringNative)
        if(DEFINED GIT_COMMIT_HASH AND NOT "${GIT_COMMIT_HASH}" STREQUAL "")
            target_compile_definitions(BAAS_workflow_authoring_test PRIVATE BAAS_GIT_COMMIT="${GIT_COMMIT_HASH}")
        else()
            target_compile_definitions(BAAS_workflow_authoring_test PRIVATE BAAS_GIT_COMMIT="unknown")
        endif()
        set_target_properties(BAAS_workflow_authoring_test PROPERTIES
                RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/tests/bin"
                RUNTIME_OUTPUT_DIRECTORY_DEBUG "${CMAKE_BINARY_DIR}/tests/bin"
                RUNTIME_OUTPUT_DIRECTORY_RELEASE "${CMAKE_BINARY_DIR}/tests/bin"
                RUNTIME_OUTPUT_DIRECTORY_RELWITHDEBINFO "${CMAKE_BINARY_DIR}/tests/bin"
                RUNTIME_OUTPUT_DIRECTORY_MINSIZEREL "${CMAKE_BINARY_DIR}/tests/bin")
        if(COMMAND baas_copy_conan_runtime_dlls)
            baas_copy_conan_runtime_dlls(BAAS_workflow_authoring_test)
        endif()
        add_test(NAME BAASWorkflowAuthoringAndWasmAbiTest COMMAND BAAS_workflow_authoring_test)

        add_test(
                NAME BAASAuthoringPureBoundaryTest
                COMMAND "${Python3_EXECUTABLE}"
                        "${BAAS_PROJECT_PATH}/tests/auto_fight_workflow/native/authoring_pure_boundary_test.py"
                        "${BAAS_PROJECT_PATH}"
        )
    endif()
endif()

if(CMAKE_SYSTEM_NAME STREQUAL "Emscripten" AND BAAS_BUILD_WASM)
    add_executable(baas_afw
            "${BAAS_PROJECT_PATH}/apps/BAAS/wasm/baas_afw_wasm.cpp")
    target_include_directories(baas_afw PRIVATE "${BAAS_PROJECT_PATH}/apps/BAAS/wasm")
    target_link_libraries(baas_afw PRIVATE BAAS::AutoFightAuthoringPure)
    if(DEFINED GIT_COMMIT_HASH AND NOT "${GIT_COMMIT_HASH}" STREQUAL "")
        target_compile_definitions(baas_afw PRIVATE BAAS_GIT_COMMIT="${GIT_COMMIT_HASH}")
    else()
        target_compile_definitions(baas_afw PRIVATE BAAS_GIT_COMMIT="unknown")
    endif()
    set(_baas_wasm_out "${CMAKE_RUNTIME_OUTPUT_DIRECTORY}")
    if(NOT _baas_wasm_out)
        set(_baas_wasm_out "${CMAKE_BINARY_DIR}/bin")
    endif()
    set_target_properties(baas_afw PROPERTIES
            OUTPUT_NAME "baas_afw"
            RUNTIME_OUTPUT_DIRECTORY "${_baas_wasm_out}")
    # Preserve structured parser diagnostics for thrown JSON exceptions in WebAssembly.
    target_compile_options(BAAS_auto_fight_workflow_core PRIVATE -fexceptions)
    target_compile_options(BAAS_auto_fight_authoring_pure PRIVATE -fexceptions)
    target_compile_options(baas_afw PRIVATE -fexceptions)
    target_link_options(baas_afw PRIVATE
            --no-entry
            -fexceptions
            "-sENVIRONMENT=web,worker"
            "-sMIN_CHROME_VERSION=64"
            "-sWASM_BIGINT=0"
            "-sMODULARIZE=1"
            "-sEXPORT_ES6=1"
            "-sEXPORT_NAME=createBaasAfwModule"
            "-sALLOW_MEMORY_GROWTH=1"
            "-sEXPORTED_FUNCTIONS=[\"_baas_afw_invoke\",\"_baas_afw_free\",\"_malloc\",\"_free\"]"
            "-sEXPORTED_RUNTIME_METHODS=[\"UTF8ToString\",\"stringToUTF8\",\"lengthBytesUTF8\",\"getValue\",\"setValue\",\"HEAPU8\",\"HEAPU32\"]"
    )
    add_custom_command(
            TARGET baas_afw POST_BUILD
            COMMAND "${Python3_EXECUTABLE}" -c
                    "import json, pathlib, re; src = pathlib.Path(r'${BAAS_WORKFLOW_GENERATED_SOURCE}').read_text(encoding='utf-8'); m = re.search(r'\\.identity\\s*=\\s*\"([0-9a-f]+)\"', src); out = pathlib.Path(r'${_baas_wasm_out}') / 'contract-manifest.json'; out.write_text(json.dumps({'protocol_version': 1, 'baas_cpp_commit': '${GIT_COMMIT_HASH}', 'resource_identity': m.group(1) if m else ''}, indent=2) + '\\n', encoding='utf-8')"
            VERBATIM
    )
endif()
