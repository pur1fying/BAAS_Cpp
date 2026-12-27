#ifndef BAAS_CPP_CLI_OCRSERVECOMMAND_H_
#define BAAS_CPP_CLI_OCRSERVECOMMAND_H_

#include <string>

#include "cli/BAASOcrCommand.h"
#include "core_defines.h"

BAAS_NAMESPACE_BEGIN

int run_ocr_serve(
        const BAASOcrServeOptions& options,
        const std::string& captured_ipc_token = {}
);

BAAS_NAMESPACE_END

#endif // BAAS_CPP_CLI_OCRSERVECOMMAND_H_
