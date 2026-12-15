#ifndef BAAS_CPP_CLI_OCRCONNECTION_H_
#define BAAS_CPP_CLI_OCRCONNECTION_H_

#include <memory>

#include "cli/CliParser.h"
#include "ocr_server/IOcrBackend.h"

BAAS_NAMESPACE_BEGIN

std::unique_ptr<IOcrBackend> connect_ocr(const CliRequest& request);

BAAS_NAMESPACE_END

#endif // BAAS_CPP_CLI_OCRCONNECTION_H_
