#ifndef BAAS_CPP_CLI_CLIPARSER_H_
#define BAAS_CPP_CLI_CLIPARSER_H_

#include <map>
#include <string>
#include <vector>

#include "core_defines.h"

BAAS_NAMESPACE_BEGIN

enum class CliCommand {
    HELP, VERSION, INFO, CHECK, MCP, FIGHT, OCR_RUN, OCR_TEST, OCR_SERVE
};

struct CliRequest {
    CliCommand command = CliCommand::HELP;
    std::map<std::string, std::string> options;
    std::vector<std::string> arguments;
    bool legacy = false;

    std::string value(const std::string& flag, const std::string& fallback = {}) const;
    int number(const std::string& flag, int fallback, int minimum, int maximum) const;
};

void parse_cli(const std::vector<std::string>& arguments, CliRequest& request);

BAAS_NAMESPACE_END

#endif // BAAS_CPP_CLI_CLIPARSER_H_
