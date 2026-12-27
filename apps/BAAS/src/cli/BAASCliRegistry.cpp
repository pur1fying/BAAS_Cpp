#include "cli/BAASCliRegistry.h"

#include <algorithm>
#include <array>

#include "cli/BAASCheckCommand.h"
#include "cli/BAASFightCommand.h"
#include "cli/BAASInfoCommand.h"
#include "cli/BAASMcpCommand.h"
#include "cli/BAASOcrCommand.h"
#include "cli/BAASVersionCommand.h"

BAAS_NAMESPACE_BEGIN

namespace {

constexpr std::array<std::string_view, 2> kSharedHostCapabilities = {
    "log.jsonl.v1",
    "host.control_rpc.v1"
};

void append_unique(
        std::vector<std::string_view>& dest,
        std::string_view value
)
{
    if (std::find(dest.begin(), dest.end(), value) == dest.end()) {
        dest.push_back(value);
    }
}

void collect_capabilities_recursive(
        const BAASCliCommandSpec& spec,
        std::vector<std::string_view>& out
)
{
    for (const std::string_view cap : spec.capabilities) {
        append_unique(out, cap);
    }
    for (const BAASCliCommandSpec* sub : spec.subcommands) {
        if (sub != nullptr) {
            collect_capabilities_recursive(*sub, out);
        }
    }
}

void collect_leaf_paths_recursive(
        const BAASCliCommandSpec& spec,
        std::vector<std::string_view>& out
)
{
    if (!spec.is_group()) {
        out.push_back(spec.full_path);
        return;
    }
    for (const BAASCliCommandSpec* sub : spec.subcommands) {
        if (sub != nullptr) {
            collect_leaf_paths_recursive(*sub, out);
        }
    }
}

const BAASCliCommandSpec* find_by_id_recursive(
        const BAASCliCommandSpec& spec,
        std::string_view id
) noexcept
{
    if (spec.id == id) {
        return &spec;
    }
    for (const BAASCliCommandSpec* sub : spec.subcommands) {
        if (sub != nullptr) {
            if (const BAASCliCommandSpec* found = find_by_id_recursive(*sub, id); found != nullptr) {
                return found;
            }
        }
    }
    return nullptr;
}

} // namespace

std::span<const BAASCliCommandSpec* const> BAASCliRegistry::root_commands() noexcept
{
    static const std::array<const BAASCliCommandSpec*, 6> kRootCommands = {
        &baas_version_command_spec(),
        &baas_info_command_spec(),
        &baas_check_command_spec(),
        &baas_fight_command_spec(),
        &baas_ocr_group_command_spec(),
        &baas_mcp_command_spec()
    };
    return kRootCommands;
}

const BAASCliCommandSpec* BAASCliRegistry::find_root_command(std::string_view token) noexcept
{
    for (const BAASCliCommandSpec* spec : root_commands()) {
        if (spec != nullptr && spec->name == token) {
            return spec;
        }
    }
    return nullptr;
}

const BAASCliCommandSpec* BAASCliRegistry::find_subcommand(
        const BAASCliCommandSpec& group,
        std::string_view token
) noexcept
{
    for (const BAASCliCommandSpec* sub : group.subcommands) {
        if (sub != nullptr && sub->name == token) {
            return sub;
        }
    }
    return nullptr;
}

const BAASCliCommandSpec* BAASCliRegistry::find_by_id(std::string_view id) noexcept
{
    for (const BAASCliCommandSpec* spec : root_commands()) {
        if (spec != nullptr) {
            if (const BAASCliCommandSpec* found = find_by_id_recursive(*spec, id); found != nullptr) {
                return found;
            }
        }
    }
    return nullptr;
}

const BAASCliCommandSpec* BAASCliRegistry::default_legacy_command() noexcept
{
    for (const BAASCliCommandSpec* spec : root_commands()) {
        if (spec != nullptr && spec->is_default_legacy_target) {
            return spec;
        }
    }
    return nullptr;
}

std::vector<std::string_view> BAASCliRegistry::collect_capabilities()
{
    std::vector<std::string_view> out;
    for (const BAASCliCommandSpec* spec : root_commands()) {
        if (spec != nullptr) {
            collect_capabilities_recursive(*spec, out);
        }
    }
    for (const std::string_view cap : kSharedHostCapabilities) {
        append_unique(out, cap);
    }
    return out;
}

std::vector<std::string_view> BAASCliRegistry::collect_leaf_command_paths()
{
    std::vector<std::string_view> out;
    for (const BAASCliCommandSpec* spec : root_commands()) {
        if (spec != nullptr) {
            collect_leaf_paths_recursive(*spec, out);
        }
    }
    return out;
}

BAAS_NAMESPACE_END
