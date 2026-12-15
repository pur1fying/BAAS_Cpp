# Resolve a release string independently of project()'s numeric VERSION.
cmake_minimum_required(VERSION 3.22)

function(baas_resolve_version source_dir)
    set(version "${BAAS_RELEASE_VERSION}")
    if(version STREQUAL "")
        execute_process(
                COMMAND git describe --tags --exact-match --match "v[0-9]*" HEAD
                WORKING_DIRECTORY "${source_dir}"
                RESULT_VARIABLE result OUTPUT_VARIABLE version
                OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET
        )
        if(NOT result STREQUAL "0")
            set(version "0.0.0-dev")
        endif()
    endif()

    if(version MATCHES "^v")
        string(SUBSTRING "${version}" 1 -1 version)
    endif()
    set(number "(0|[1-9][0-9]*)")
    set(identifier "(${number}|[0-9]*[A-Za-z-][0-9A-Za-z-]*)")
    set(build "[0-9A-Za-z-]+")
    if(NOT version MATCHES "^(${number}[.]${number}[.]${number})(-.*|[+].*)?$")
        message(FATAL_ERROR "Invalid BAAS release version: ${version}")
    endif()
    set(numeric "${CMAKE_MATCH_1}")
    set(suffix "${CMAKE_MATCH_5}")
    if(NOT suffix MATCHES "^(-${identifier}([.]${identifier})*)?([+]${build}([.]${build})*)?$")
        message(FATAL_ERROR "Invalid BAAS release suffix: ${suffix}")
    endif()
    set(BAAS_VERSION_STRING "${version}" PARENT_SCOPE)
    set(BAAS_VERSION_NUMERIC "${numeric}" PARENT_SCOPE)
endfunction()

function(baas_source_identity)
    find_package(Python3 COMPONENTS Interpreter REQUIRED)
    execute_process(
            COMMAND "${Python3_EXECUTABLE}" "${BAAS_PROJECT_PATH}/scripts/source_identity.py" "${GIT_COMMIT_HASH}"
            WORKING_DIRECTORY "${BAAS_PROJECT_PATH}"
            OUTPUT_VARIABLE identity OUTPUT_STRIP_TRAILING_WHITESPACE
            COMMAND_ERROR_IS_FATAL ANY
    )
    # Reconfigure on source edits and on branch changes in linked worktrees.
    execute_process(
            COMMAND git ls-files --cached --others --exclude-standard
                    -- apps cmake include src resource scripts tools tests deploy
                    CMakeLists.txt CMakePresets.json resources.lock.json
            WORKING_DIRECTORY "${BAAS_PROJECT_PATH}"
            OUTPUT_VARIABLE sources OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET
    )
    string(REPLACE "\n" ";" sources "${sources}")
    foreach(source IN LISTS sources)
        if(EXISTS "${BAAS_PROJECT_PATH}/${source}" AND NOT source MATCHES "__pycache__|[.]pyc$")
            set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${BAAS_PROJECT_PATH}/${source}")
        endif()
    endforeach()
    execute_process(
            COMMAND git symbolic-ref -q HEAD
            WORKING_DIRECTORY "${BAAS_PROJECT_PATH}"
            OUTPUT_VARIABLE branch OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET
    )
    execute_process(
            COMMAND git rev-parse --path-format=absolute --git-path refs/tags
            WORKING_DIRECTORY "${BAAS_PROJECT_PATH}"
            OUTPUT_VARIABLE tags OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET
    )
    if(tags)
        file(GLOB release_refs CONFIGURE_DEPENDS "${tags}/v[0-9]*")
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${release_refs})
    endif()
    foreach(ref HEAD index packed-refs ${branch})
        execute_process(
                COMMAND git rev-parse --path-format=absolute --git-path "${ref}"
                WORKING_DIRECTORY "${BAAS_PROJECT_PATH}"
                OUTPUT_VARIABLE path OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET
        )
        if(EXISTS "${path}")
            set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${path}")
        endif()
    endforeach()
    set(GIT_COMMIT_HASH "${identity}" PARENT_SCOPE)
endfunction()

function(baas_configure_version)
    string(TOLOWER "${CMAKE_SYSTEM_NAME}" os)
    string(TOLOWER "${CMAKE_SYSTEM_PROCESSOR}" arch)
    if(ANDROID)
        set(arch "${CMAKE_ANDROID_ARCH_ABI}")
    elseif(CMAKE_OSX_ARCHITECTURES)
        set(arch "${CMAKE_OSX_ARCHITECTURES}")
    elseif(MSVC)
        string(TOLOWER "${MSVC_CXX_ARCHITECTURE_ID}" arch)
    endif()
    if(arch MATCHES "^(amd64|x64)$")
        set(arch x86_64)
    elseif(arch STREQUAL "arm64")
        set(arch aarch64)
    endif()
    set(BAAS_PLATFORM_ID "${os}-${arch}")
    if(BAAS_APP_USE_CUDA OR BAAS_OCR_SERVER_USE_CUDA)
        string(APPEND BAAS_PLATFORM_ID "-cuda")
    endif()
    get_property(BAAS_ORT_PACKAGE_VERSION GLOBAL PROPERTY BAAS_ORT_PACKAGE_VERSION)
    foreach(field GIT_BRANCH GIT_COMMIT_AUTHOR GIT_COMMIT_EMAIL GIT_COMMIT_TITLE GIT_COMMIT_DATE)
        string(REPLACE "\\" "\\\\" ${field} "${${field}}")
        string(REPLACE "\"" "\\\"" ${field} "${${field}}")
    endforeach()
    configure_file("${BAAS_PROJECT_PATH}/cmake/version.h.in" "${CMAKE_BINARY_DIR}/BAAS_version.h" @ONLY)
    configure_file("${BAAS_PROJECT_PATH}/cmake/version.txt.in" "${CMAKE_BINARY_DIR}/BAAS_version.txt" @ONLY)
endfunction()

if(CMAKE_SCRIPT_MODE_FILE STREQUAL CMAKE_CURRENT_LIST_FILE)
    baas_resolve_version("${CMAKE_CURRENT_SOURCE_DIR}")
    execute_process(COMMAND "${CMAKE_COMMAND}" -E echo "v${BAAS_VERSION_STRING}")
endif()
