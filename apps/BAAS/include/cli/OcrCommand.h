#ifndef BAAS_CPP_CLI_OCRCOMMAND_H_
#define BAAS_CPP_CLI_OCRCOMMAND_H_

#include "cli/BAASOcrCommand.h"
#include "core_defines.h"

BAAS_NAMESPACE_BEGIN

int run_ocr_run_command(const BAASOcrRunOptions& options);

int run_ocr_test_command(const BAASOcrTestOptions& options);

BAAS_NAMESPACE_END

#endif // BAAS_CPP_CLI_OCRCOMMAND_H_
