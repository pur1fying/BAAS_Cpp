BAAS_hr_LOG("APP BAAS_OCR_SERVER")

set(CMAKE_CXX_STANDARD 20)

include(${CMAKE_CURRENT_LIST_DIR}/cmake/Version.cmake)

project(BAAS_OCR_SERVER VERSION ${BAAS_OCR_SERVER_VERSION})

configure_file(
        ${CMAKE_CURRENT_LIST_DIR}/cmake/version.h.in
        ${CMAKE_BINARY_DIR}/BAAS_OCR_version.h
)

configure_file(
        ${CMAKE_CURRENT_LIST_DIR}/cmake/version.txt.in
        ${CMAKE_BINARY_DIR}/BAAS_OCR_version.txt
)

# CUDA is only available in Windows and Linux
option(BAAS_OCR_SERVER_USE_CUDA      "Ocr Server Use CUDA"       OFF)
option(BAAS_OCR_SERVER_ANDROID_BUILD "Build Android Application" OFF)

baas_require_runtime_resources(
        global_config
        static_config
        ocr_models
)

if (MSVC)
    add_compile_options("$<$<C_COMPILER_ID:MSVC>:/utf-8>")
    add_compile_options("$<$<CXX_COMPILER_ID:MSVC>:/utf-8>")
    add_compile_options("$<$<C_COMPILER_ID:MSVC>:/MP>")
    add_compile_options("$<$<CXX_COMPILER_ID:MSVC>:/MP>")
    add_compile_options(/W0)
endif()

set(
        BAAS_OCR_ENGINE_SOURCES
        "${BAAS_PROJECT_PATH}/src/ocr/AngleNet.cpp"
        "${BAAS_PROJECT_PATH}/src/ocr/BAASOCR.cpp"
        "${BAAS_PROJECT_PATH}/src/ocr/CrnnNet.cpp"
        "${BAAS_PROJECT_PATH}/src/ocr/DbNet.cpp"
        "${BAAS_PROJECT_PATH}/src/ocr/OcrLite.cpp"
        "${BAAS_PROJECT_PATH}/src/ocr/OcrUtils.cpp"
        "${BAAS_PROJECT_PATH}/src/ocr/clipper.cpp"
)

set(
        BAAS_OCR_SERVER_APP_SOURCES
        "${CMAKE_CURRENT_LIST_DIR}/src/server.cpp"
        "${CMAKE_CURRENT_LIST_DIR}/src/utils.cpp"
)

if(NOT ${TARGET_OS_NAME} STREQUAL "Android")
    add_executable(
            BAAS_ocr_server
            baas_ocr_main.cpp
            ${BAAS_OCR_SERVER_APP_SOURCES}
            ${BAAS_OCR_ENGINE_SOURCES}
    )
else()
    set(CMAKE_C_LINK_OPTIONS_IPO "-fuse-ld=lld")
    set(CMAKE_CXX_LINK_OPTIONS_IPO "-fuse-ld=lld")
    set(CMAKE_INTERPROCEDURAL_OPTIMIZATION TRUE)

    add_library(
            BAAS_ocr_server
            SHARED
            native-lib.cpp
            "${CMAKE_CURRENT_LIST_DIR}/src/android/exports.cpp"
            ${BAAS_OCR_SERVER_APP_SOURCES}
            ${BAAS_OCR_ENGINE_SOURCES}
    )
endif()

BAAS_sub_title_LOG("BAAS_ocr_server ${TARGET_OS_NAME} Configure")
include(${CMAKE_CURRENT_LIST_DIR}/cmake/${TARGET_OS_NAME}.cmake)

target_include_directories(
        BAAS_ocr_server
        PRIVATE
        ${CMAKE_CURRENT_LIST_DIR}/include
        ${BAAS_PROJECT_PATH}/include
        ${CMAKE_BINARY_DIR}
)

if(TARGET_OS_NAME STREQUAL "Windows")
    set(ICON_RESOURCE "${CMAKE_CURRENT_LIST_DIR}/src/rc/logo.ico")
    set(RES_FILE "${CMAKE_CURRENT_LIST_DIR}/src/rc/app.rc")
    target_sources(BAAS_ocr_server PRIVATE ${RES_FILE})
endif()
