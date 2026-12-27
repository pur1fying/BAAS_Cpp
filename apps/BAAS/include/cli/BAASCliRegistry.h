#ifndef BAAS_CPP_APPS_BAAS_CLI_BAASCLIREGISTRY_H_
#define BAAS_CPP_APPS_BAAS_CLI_BAASCLIREGISTRY_H_

#include <span>
#include <string_view>
#include <vector>

#include "cli/BAASCliCommandSpec.h"
#include "core_defines.h"

BAAS_NAMESPACE_BEGIN

class BAASCliRegistry {
public:
    [[nodiscard]] static std::span<const BAASCliCommandSpec* const> root_commands() noexcept;

    [[nodiscard]] static const BAASCliCommandSpec* find_root_command(
            std::string_view token
    ) noexcept;

    [[nodiscard]] static const BAASCliCommandSpec* find_subcommand(
            const BAASCliCommandSpec& group,
            std::string_view token
    ) noexcept;

    [[nodiscard]] static const BAASCliCommandSpec* find_by_id(
            std::string_view id
    ) noexcept;

    [[nodiscard]] static const BAASCliCommandSpec* default_legacy_command() noexcept;

    [[nodiscard]] static std::vector<std::string_view> collect_capabilities();

    [[nodiscard]] static std::vector<std::string_view> collect_leaf_command_paths();
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_APPS_BAAS_CLI_BAASCLIREGISTRY_H_
