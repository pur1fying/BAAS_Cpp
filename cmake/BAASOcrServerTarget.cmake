include_guard(GLOBAL)

# Keep the client and server handshake in sync even when MSVC include discovery is localized.
set_property(SOURCE
        "${BAAS_PROJECT_PATH}/src/ocr_server/OcrServer.cpp"
        "${BAAS_PROJECT_PATH}/src/ocr_server/RemoteOcrClient.cpp"
        APPEND PROPERTY OBJECT_DEPENDS "${CMAKE_BINARY_DIR}/BAAS_version.h"
)

add_library(BAAS_ocr_server_core STATIC
        "${BAAS_PROJECT_PATH}/src/ocr_server/OcrServer.cpp"
        "${BAAS_PROJECT_PATH}/src/ocr_server/OcrPriorityScheduler.cpp"
)
add_library(BAAS::OcrServer ALIAS BAAS_ocr_server_core)
_baas_apply_strict_compile_options(BAAS_ocr_server_core)
target_include_directories(BAAS_ocr_server_core PRIVATE "${CMAKE_BINARY_DIR}")
target_link_libraries(BAAS_ocr_server_core PUBLIC BAAS::OcrEngine BAAS::LocalHttp)
if(NOT TARGET_OS_NAME STREQUAL "Android")
    target_link_libraries(BAAS_ocr_server_core PUBLIC BAAS::Ipc)
    add_library(BAAS_remote_ocr_client STATIC "${BAAS_PROJECT_PATH}/src/ocr_server/RemoteOcrClient.cpp")
    add_library(BAAS::RemoteOcrClient ALIAS BAAS_remote_ocr_client)
    _baas_apply_strict_compile_options(BAAS_remote_ocr_client)
    target_include_directories(BAAS_remote_ocr_client PRIVATE "${CMAKE_BINARY_DIR}")
    target_link_libraries(BAAS_remote_ocr_client PUBLIC BAAS::Ipc BAAS::LocalHttp BAAS::OpenCV BAAS::nlohmann_json)
endif()
