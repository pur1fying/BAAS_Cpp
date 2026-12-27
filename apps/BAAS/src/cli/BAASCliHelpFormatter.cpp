#include "cli/BAASCliHelpFormatter.h"

#include <algorithm>
#include <cstddef>
#include <sstream>
#include <utility>
#include <vector>

#include "cli/BAASCliRegistry.h"

BAAS_NAMESPACE_BEGIN

namespace {

std::string format_option_label(const BAASCliOptionSpec& opt)
{
    std::string label;
    if (opt.short_name != '\0') {
        label.push_back('-');
        label.push_back(opt.short_name);
        label += ", ";
    }
    label.append(opt.long_name);
    if (opt.kind != BAASCliOptionKind::FLAG) {
        label.push_back(' ');
        if (!opt.value_name.empty()) {
            label.append(opt.value_name);
        } else {
            label += "<value>";
        }
    }
    return label;
}

std::string format_option_description(const BAASCliOptionSpec& opt)
{
    std::string text(opt.description);
    if (!opt.allowed_values.empty()) {
        text += " [values: ";
        for (std::size_t i = 0; i < opt.allowed_values.size(); ++i) {
            if (i > 0) {
                text += "|";
            }
            text.append(opt.allowed_values[i]);
        }
        text += "]";
    }
    if (opt.required) {
        text += " [required]";
    } else if (!opt.default_text.empty()) {
        text += " [default: ";
        text.append(opt.default_text);
        text += "]";
    }
    return text;
}

std::string_view option_group_heading(BAASCliOptionGroupId group) noexcept
{
    switch (group) {
        case BAASCliOptionGroupId::PROJECT_DIR:
            return "Project Options";
        case BAASCliOptionGroupId::JSON_OUTPUT:
            return "Output Options";
        case BAASCliOptionGroupId::LOGGING:
            return "Logging Options";
        case BAASCliOptionGroupId::SUPERVISION:
            return "Supervision Options";
        case BAASCliOptionGroupId::CONTROL_HANDLE:
            return "Control Channel Options";
        case BAASCliOptionGroupId::OCR_CLIENT:
            return "OCR Client Options";
        case BAASCliOptionGroupId::WORKFLOW:
            return "Workflow Options";
        case BAASCliOptionGroupId::NETWORK:
            return "Network Options";
        case BAASCliOptionGroupId::GENERAL:
        default:
            return "Options";
    }
}

void append_aligned_rows(
        std::ostringstream& oss,
        const std::vector<std::pair<std::string, std::string>>& rows
)
{
    std::size_t max_width = 0;
    for (const auto& [left, right] : rows) {
        (void)right;
        max_width = (std::max)(max_width, left.size());
    }
    const std::size_t col_width = (std::min)(max_width + 2, static_cast<std::size_t>(40));
    for (const auto& [left, right] : rows) {
        oss << "  " << left;
        if (left.size() + 2 <= col_width) {
            oss << std::string(col_width - left.size(), ' ');
        } else {
            oss << "  ";
        }
        oss << right << '\n';
    }
}

} // namespace

std::string BAASCliHelpFormatter::format_root_help(std::string_view program_name)
{
    std::ostringstream oss;
    oss << "Usage: " << program_name << " <command> [subcommand] [options] [arguments]\n\n"
        << "Commands:\n";

    std::vector<std::pair<std::string, std::string>> command_rows;
    for (const BAASCliCommandSpec* cmd : BAASCliRegistry::root_commands()) {
        if (cmd == nullptr) {
            continue;
        }
        command_rows.emplace_back(std::string(cmd->full_path), std::string(cmd->summary));
        for (const BAASCliCommandSpec* sub : cmd->subcommands) {
            if (sub != nullptr) {
                command_rows.emplace_back(std::string(sub->full_path), std::string(sub->summary));
            }
        }
    }
    append_aligned_rows(oss, command_rows);

    oss << "\nLegacy Aliases:\n";
    std::vector<std::pair<std::string, std::string>> legacy_rows;
    for (const BAASCliCommandSpec* cmd : BAASCliRegistry::root_commands()) {
        if (cmd == nullptr) {
            continue;
        }
        if (!cmd->aliases.empty()) {
            std::string alias_text;
            for (std::size_t i = 0; i < cmd->aliases.size(); ++i) {
                if (i > 0) {
                    alias_text += ", ";
                }
                alias_text.append(cmd->aliases[i]);
            }
            legacy_rows.emplace_back(alias_text, "Alias for '" + std::string(cmd->full_path) + "'");
        } else if (cmd->supports_legacy_flag) {
            legacy_rows.emplace_back("--" + std::string(cmd->name), "Legacy mode for '" + std::string(cmd->full_path) + "'");
        } else if (cmd->is_default_legacy_target) {
            legacy_rows.emplace_back("--<fight-option> ...", "Implicit legacy '" + std::string(cmd->full_path) + "' invocation");
        }
    }
    append_aligned_rows(oss, legacy_rows);

    oss << "\nOptions:\n"
        << "  -h, --help                Show this help message and exit\n\n"
        << "Run '" << program_name << " <command> --help' for command-specific options.\n";
    return oss.str();
}

std::string BAASCliHelpFormatter::format_group_help(
        const BAASCliCommandSpec& group,
        std::string_view program_name
)
{
    std::ostringstream oss;
    oss << "Usage: " << program_name << ' ' << group.full_path << " <subcommand> [options]\n";
    if (!group.description.empty()) {
        oss << '\n' << group.description << '\n';
    } else if (!group.summary.empty()) {
        oss << '\n' << group.summary << '\n';
    }

    oss << "\nSubcommands:\n";
    std::vector<std::pair<std::string, std::string>> rows;
    for (const BAASCliCommandSpec* sub : group.subcommands) {
        if (sub != nullptr) {
            rows.emplace_back(std::string(sub->name), std::string(sub->summary));
        }
    }
    append_aligned_rows(oss, rows);

    oss << "\nOptions:\n"
        << "  -h, --help                Show this help message and exit\n\n"
        << "Run '" << program_name << ' ' << group.full_path
        << " <subcommand> --help' for subcommand options.\n";
    return oss.str();
}

std::string BAASCliHelpFormatter::format_command_help(
        const BAASCliCommandSpec& command,
        std::string_view program_name,
        bool omit_command_path
)
{
    if (command.is_group()) {
        return format_group_help(command, program_name);
    }

    std::ostringstream oss;
    oss << "Usage: " << program_name;
    if (!omit_command_path && !command.full_path.empty()) {
        oss << ' ' << command.full_path;
    }
    if (!command.usage_override.empty()) {
        oss << ' ' << command.usage_override;
    } else {
        oss << " [options]";
        if (command.positionals.max_count > 0 && !command.positionals.name.empty()) {
            oss << ' ';
            if (command.positionals.min_count == 0) {
                oss << '[' << command.positionals.name << ']';
            } else {
                oss << command.positionals.name;
            }
        }
    }
    oss << '\n';

    if (!command.description.empty()) {
        oss << '\n' << command.description << '\n';
    } else if (!command.summary.empty()) {
        oss << '\n' << command.summary << '\n';
    }

    if (command.positionals.max_count > 0 && !command.positionals.name.empty()) {
        oss << "\nArguments:\n";
        std::vector<std::pair<std::string, std::string>> arg_rows = {
            {std::string(command.positionals.name), std::string(command.positionals.description)}
        };
        append_aligned_rows(oss, arg_rows);
    }

    std::vector<BAASCliOptionGroupId> group_order;
    for (const BAASCliOptionSpec& opt : command.options) {
        if (std::find(group_order.begin(), group_order.end(), opt.group) == group_order.end()) {
            group_order.push_back(opt.group);
        }
    }

    if (group_order.size() <= 1) {
        oss << "\nOptions:\n";
        std::vector<std::pair<std::string, std::string>> opt_rows;
        opt_rows.reserve(command.options.size() + 1);
        for (const BAASCliOptionSpec& opt : command.options) {
            opt_rows.emplace_back(format_option_label(opt), format_option_description(opt));
        }
        opt_rows.emplace_back("-h, --help", "Show this help message and exit");
        append_aligned_rows(oss, opt_rows);
    } else {
        for (const BAASCliOptionGroupId group : group_order) {
            oss << '\n' << option_group_heading(group) << ":\n";
            std::vector<std::pair<std::string, std::string>> group_rows;
            for (const BAASCliOptionSpec& opt : command.options) {
                if (opt.group == group) {
                    group_rows.emplace_back(format_option_label(opt), format_option_description(opt));
                }
            }
            append_aligned_rows(oss, group_rows);
        }
        oss << "\nHelp:\n";
        append_aligned_rows(oss, {{"-h, --help", "Show this help message and exit"}});
    }

    if (!command.aliases.empty()) {
        oss << "\nAliases: ";
        for (std::size_t i = 0; i < command.aliases.size(); ++i) {
            if (i > 0) {
                oss << ", ";
            }
            oss << command.aliases[i];
        }
        oss << '\n';
    }

    return oss.str();
}

void BAASCliHelpFormatter::write_help(
        std::ostream& out,
        std::string_view text
)
{
    out.write(text.data(), static_cast<std::streamsize>(text.size()));
    out.flush();
}

BAAS_NAMESPACE_END
