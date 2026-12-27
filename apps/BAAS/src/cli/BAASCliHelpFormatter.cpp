#include "cli/BAASCliHelpFormatter.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <utility>
#include <vector>

#include "cli/BAASCliCore.h"

BAAS_NAMESPACE_BEGIN

namespace {

using HelpRow = std::pair<std::string, std::string>;
struct HelpSection { std::string_view heading; std::vector<HelpRow> rows; };

std::string format_opt_label(const BAASCliOptionSpec& opt)
{
    std::string s(opt.long_name);
    if (opt.kind != BAASCliOptionKind::FLAG) {
        s.push_back(' ');
        s.append(opt.value_name.empty() ? std::string_view("<value>") : opt.value_name);
    }
    return s;
}

std::string format_opt_desc(const BAASCliOptionSpec& opt)
{
    std::string text(opt.description);
    auto tag = [&](std::string_view t) {
        if (!text.empty()) {
            text.push_back(' ');
        }
        text.append(t);
    };
    if (!opt.allowed_values.empty()) {
        std::string vals = "[values: ";
        for (std::size_t i = 0; i < opt.allowed_values.size(); ++i) {
            if (i > 0) {
                vals.push_back('|');
            }
            vals.append(opt.allowed_values[i]);
        }
        vals.push_back(']');
        tag(vals);
    }
    if (opt.required) {
        tag("[required]");
    } else if (!opt.default_text.empty()) {
        tag("[default: " + std::string(opt.default_text) + "]");
    }
    return text;
}

std::string_view group_heading(BAASCliOptionGroupId g) noexcept
{
    switch (g) {
        case BAASCliOptionGroupId::LOGGING: return "Logging Options";
        case BAASCliOptionGroupId::CONTROL_HANDLE: return "Control Channel Options";
        case BAASCliOptionGroupId::OCR_CLIENT: return "OCR Client Options";
        case BAASCliOptionGroupId::WORKFLOW: return "Workflow Options";
        case BAASCliOptionGroupId::NETWORK: return "Network Options";
        default: return "Options";
    }
}

void append_sections(std::string& out, const std::vector<HelpSection>& sections)
{
    std::size_t max_w = 0;
    for (const HelpSection& sec : sections) {
        for (const auto& [left, right] : sec.rows) {
            (void)right;
            max_w = (std::max)(max_w, left.size());
        }
    }
    const std::size_t col_w = (std::min)(max_w + 2, std::size_t{40});
    for (const HelpSection& sec : sections) {
        if (sec.rows.empty()) {
            continue;
        }
        out.append("\n").append(sec.heading).append(":\n");
        for (const auto& [left, right] : sec.rows) {
            out.append("  ").append(left);
            out.append((left.size() + 2 <= col_w) ? (col_w - left.size()) : 2, ' ');
            out.append(right).push_back('\n');
        }
    }
}

} // namespace

std::string BAASCliHelpFormatter::format_root_help(std::string_view program_name)
{
    std::string out;
    out.reserve(1536);
    out.append("Usage: ").append(program_name).append(" <command> [subcommand] [options] [arguments]\n");

    HelpSection cmds{"Commands", {}};
    HelpSection legacy{"Legacy Aliases", {}};
    for (const auto& ref : baas_cli_root_commands()) {
        const BAASCliCommandSpec& c = ref.get();
        cmds.rows.emplace_back(std::string(c.full_path), std::string(c.summary));
        for (const BAASCliCommandSpec& sub : c.subcommands) {
            cmds.rows.emplace_back(std::string(sub.full_path), std::string(sub.summary));
        }
        if (!c.aliases.empty()) {
            std::string a;
            for (std::size_t i = 0; i < c.aliases.size(); ++i) {
                if (i > 0) {
                    a.append(", ");
                }
                a.append(c.aliases[i]);
            }
            legacy.rows.emplace_back(std::move(a), "Alias for '" + std::string(c.full_path) + "'");
        } else if (c.id == "check" || c.id == "mcp") {
            legacy.rows.emplace_back("--" + std::string(c.name), "Legacy mode for '" + std::string(c.full_path) + "'");
        } else if (c.is_default_legacy_target) {
            legacy.rows.emplace_back("--<" + std::string(c.name) + "-option> ...", "Implicit legacy '" + std::string(c.full_path) + "' invocation");
        }
    }

    append_sections(out, {std::move(cmds), std::move(legacy), {"Options", {{"-h, --help", "Show this help message and exit"}}}});
    out.append("\nRun '").append(program_name).append(" <command> --help' for command-specific options.\n");
    return out;
}

std::string BAASCliHelpFormatter::format_group_help(const BAASCliCommandSpec& group, std::string_view program_name)
{
    std::string out;
    out.reserve(512);
    out.append("Usage: ").append(program_name).append(" ").append(group.full_path).append(" <subcommand> [options]\n");
    const std::string_view intro = group.description.empty() ? group.summary : group.description;
    if (!intro.empty()) {
        out.append("\n").append(intro).push_back('\n');
    }
    HelpSection subs{"Subcommands", {}};
    for (const BAASCliCommandSpec& sub : group.subcommands) {
        subs.rows.emplace_back(std::string(sub.name), std::string(sub.summary));
    }
    append_sections(out, {std::move(subs), {"Options", {{"-h, --help", "Show this help message and exit"}}}});
    out.append("\nRun '").append(program_name).append(" ").append(group.full_path).append(" <subcommand> --help' for subcommand options.\n");
    return out;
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
    std::string out;
    out.reserve(1024);
    out.append("Usage: ").append(program_name);
    if (!omit_command_path && !command.full_path.empty()) {
        out.append(" ").append(command.full_path);
    }
    if (!command.usage_override.empty()) {
        out.append(" ").append(command.usage_override);
    } else {
        out.append(" [options]");
        if (command.positionals.max_count > 0 && !command.positionals.name.empty()) {
            out.append(command.positionals.min_count == 0
                    ? " [" + std::string(command.positionals.name) + "]"
                    : " " + std::string(command.positionals.name));
        }
    }
    out.push_back('\n');

    const std::string_view intro = command.description.empty() ? command.summary : command.description;
    if (!intro.empty()) {
        out.append("\n").append(intro).push_back('\n');
    }

    std::vector<HelpSection> sections;
    if (command.positionals.max_count > 0 && !command.positionals.name.empty()) {
        sections.push_back({"Arguments", {{std::string(command.positionals.name), std::string(command.positionals.description)}}});
    }

    // Merge 1-option groups and GENERAL into one unified Options section with single global alignment.
    std::array<std::size_t, 6> counts{};
    std::vector<BAASCliOptionGroupId> groups;
    for (const BAASCliOptionSpec& opt : command.options) {
        ++counts[static_cast<std::size_t>(opt.group)];
        if (std::find(groups.begin(), groups.end(), opt.group) == groups.end()) {
            groups.push_back(opt.group);
        }
    }

    HelpSection general{"Options", {}};
    for (const BAASCliOptionSpec& opt : command.options) {
        if (opt.group == BAASCliOptionGroupId::GENERAL || counts[static_cast<std::size_t>(opt.group)] < 2) {
            general.rows.emplace_back(format_opt_label(opt), format_opt_desc(opt));
        }
    }
    general.rows.emplace_back("-h, --help", "Show this help message and exit");
    sections.push_back(std::move(general));

    for (const BAASCliOptionGroupId g : groups) {
        if (g == BAASCliOptionGroupId::GENERAL || counts[static_cast<std::size_t>(g)] < 2) {
            continue;
        }
        HelpSection sec{group_heading(g), {}};
        for (const BAASCliOptionSpec& opt : command.options) {
            if (opt.group == g) {
                sec.rows.emplace_back(format_opt_label(opt), format_opt_desc(opt));
            }
        }
        sections.push_back(std::move(sec));
    }

    append_sections(out, sections);
    if (!command.aliases.empty()) {
        out.append("\nAliases: ");
        for (std::size_t i = 0; i < command.aliases.size(); ++i) {
            if (i > 0) {
                out.append(", ");
            }
            out.append(command.aliases[i]);
        }
        out.push_back('\n');
    }
    return out;
}

void BAASCliHelpFormatter::write_help(std::ostream& out, std::string_view text)
{
    out.write(text.data(), static_cast<std::streamsize>(text.size()));
    out.flush();
}

BAAS_NAMESPACE_END
