#ifndef BAAS_CPP_CLI_OCRCONNECTION_H_
#define BAAS_CPP_CLI_OCRCONNECTION_H_

#include <memory>
#include <string>

#include "core_defines.h"
#include "ocr_server/IOcrBackend.h"

BAAS_NAMESPACE_BEGIN

std::unique_ptr<IOcrBackend> connect_ocr(
        const std::string& endpoint,
        const std::string& runtime_file
);

BAAS_NAMESPACE_END

#endif // BAAS_CPP_CLI_OCRCONNECTION_H_
