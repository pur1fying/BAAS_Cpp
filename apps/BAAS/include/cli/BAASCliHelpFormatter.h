#ifndef BAAS_CPP_APPS_BAAS_CLI_BAASCLIHELPFORMATTER_H_
#define BAAS_CPP_APPS_BAAS_CLI_BAASCLIHELPFORMATTER_H_

#include <ostream>
#include <string>
#include <string_view>

#include "cli/BAASCliCommandSpec.h"
#include "core_defines.h"

BAAS_NAMESPACE_BEGIN

class BAASCliHelpFormatter {
public:
    [[nodiscard]] static std::string format_root_help(
            std::string_view program_name = "BAAS_APP"
    );

    [[nodiscard]] static std::string format_group_help(
            const BAASCliCommandSpec& group,
            std::string_view program_name = "BAAS_APP"
    );

    [[nodiscard]] static std::string format_command_help(
            const BAASCliCommandSpec& command,
            std::string_view program_name = "BAAS_APP",
            bool omit_command_path = false
    );

    static void write_help(
            std::ostream& out,
            std::string_view text
    );
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_APPS_BAAS_CLI_BAASCLIHELPFORMATTER_H_
