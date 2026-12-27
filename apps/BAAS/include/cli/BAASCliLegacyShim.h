#ifndef BAAS_CPP_APPS_BAAS_CLI_BAASCLILEGACYSHIM_H_
#define BAAS_CPP_APPS_BAAS_CLI_BAASCLILEGACYSHIM_H_

#include <string>
#include <vector>

#include "core_defines.h"

BAAS_NAMESPACE_BEGIN

struct BAASCliShimResult {
    bool ok = true;
    bool root_help = false;
    bool legacy_invocation = false;
    std::string legacy_source;
    int error_exit_code = 0;
    std::string error_message;
    std::vector<std::string> normalized_args;
};

// Standalone normalization shim converting legacy flags (-V, --version, --check,
// --mcp, implicit fight options) into canonical subcommand form.
class BAASCliLegacyShim {
public:
    [[nodiscard]] static BAASCliShimResult normalize(
            const std::vector<std::string>& utf8_args
    );
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_APPS_BAAS_CLI_BAASCLILEGACYSHIM_H_
