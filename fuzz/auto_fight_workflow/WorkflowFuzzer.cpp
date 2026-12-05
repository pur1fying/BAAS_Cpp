#include "module/auto_fight/workflow/WorkflowParser.h"

#include <cstddef>
#include <cstdint>
#include <string>

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size)
{
    const baas::WorkflowParseOptions options{
        .EmulatorServer = "CN",
        .EmulatorLanguage = "zh-cn",
        .error_mode = baas::WorkflowParseErrorMode::ALL,
    };
    (void)baas::parse_workflow(
            std::string(reinterpret_cast<const char*>(data), size), options);
    return 0;
}
