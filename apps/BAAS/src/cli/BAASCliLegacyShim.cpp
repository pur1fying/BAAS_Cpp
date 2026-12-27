#include "cli/BAASCliLegacyShim.h"

#include <cstddef>
#include <string_view>

#include "cli/BAASCliRegistry.h"

BAAS_NAMESPACE_BEGIN

namespace {

struct ExclusiveModeScan {
    std::vector<std::size_t> mcp_indices;
    std::vector<std::size_t> check_indices;
};

ExclusiveModeScan scan_exclusive_flags(
        const std::vector<std::string>& args,
        std::size_t start_index
)
{
    ExclusiveModeScan scan;
    for (std::size_t i = start_index; i < args.size(); ++i) {
        if (args[i] == "--") {
            break;
        }
        if (args[i] == "--mcp") {
            scan.mcp_indices.push_back(i);
        } else if (args[i] == "--check") {
            scan.check_indices.push_back(i);
        }
    }
    return scan;
}

std::vector<std::string> rewrite_with_command(
        const std::vector<std::string>& args,
        std::string_view command_name,
        std::size_t skip_index
)
{
    std::vector<std::string> out;
    out.reserve(args.size() + 1);
    out.push_back(args.front());
    out.emplace_back(command_name);
    for (std::size_t i = 1; i < args.size(); ++i) {
        if (i != skip_index) {
            out.push_back(args[i]);
        }
    }
    return out;
}

} // namespace

BAASCliShimResult BAASCliLegacyShim::normalize(
        const std::vector<std::string>& utf8_args
)
{
    BAASCliShimResult result;
    if (utf8_args.size() <= 1) {
        result.root_help = true;
        result.normalized_args = utf8_args;
        return result;
    }

    const std::string& first = utf8_args[1];
    if (first == "--help" || first == "-h") {
        result.root_help = true;
        result.normalized_args = utf8_args;
        return result;
    }

    if (first == "-V" || first == "--version") {
        const ExclusiveModeScan scan = scan_exclusive_flags(utf8_args, 2);
        if (!scan.mcp_indices.empty() || !scan.check_indices.empty()) {
            result.ok = false;
            result.error_exit_code = 2;
            result.error_message = "Exclusive mode conflict";
            return result;
        }
        result.legacy_invocation = true;
        result.legacy_source = first;
        result.normalized_args = rewrite_with_command(utf8_args, "version", 1);
        return result;
    }

    if (const BAASCliCommandSpec* explicit_cmd = BAASCliRegistry::find_root_command(first);
        explicit_cmd != nullptr) {
        const ExclusiveModeScan scan = scan_exclusive_flags(utf8_args, 2);
        if (!scan.mcp_indices.empty() || !scan.check_indices.empty()) {
            result.ok = false;
            result.error_exit_code = explicit_cmd->cli_error_exit_code;
            result.error_message = "Exclusive mode conflict";
            return result;
        }
        result.normalized_args = utf8_args;
        return result;
    }

    if (first.starts_with("--") && first != "--") {
        const ExclusiveModeScan scan = scan_exclusive_flags(utf8_args, 1);
        const std::size_t exclusive_total = scan.mcp_indices.size() + scan.check_indices.size();
        if (exclusive_total > 1) {
            result.ok = false;
            result.error_exit_code = 1;
            result.error_message = "Exclusive mode conflict";
            return result;
        }
        if (scan.mcp_indices.size() == 1) {
            result.legacy_invocation = true;
            result.legacy_source = "--mcp";
            result.normalized_args = rewrite_with_command(utf8_args, "mcp", scan.mcp_indices.front());
            return result;
        }
        if (scan.check_indices.size() == 1) {
            result.legacy_invocation = true;
            result.legacy_source = "--check";
            result.normalized_args = rewrite_with_command(utf8_args, "check", scan.check_indices.front());
            return result;
        }

        const BAASCliCommandSpec* fallback_cmd = BAASCliRegistry::default_legacy_command();
        if (fallback_cmd == nullptr) {
            result.ok = false;
            result.error_exit_code = 2;
            result.error_message = "Unknown command";
            return result;
        }
        result.legacy_invocation = true;
        result.legacy_source = "implicit-fight";
        result.normalized_args = rewrite_with_command(utf8_args, fallback_cmd->name, utf8_args.size());
        return result;
    }

    result.ok = false;
    result.error_exit_code = 2;
    result.error_message = "Unknown command";
    return result;
}

BAAS_NAMESPACE_END
