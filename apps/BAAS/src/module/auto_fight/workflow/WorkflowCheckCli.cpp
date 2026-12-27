#include "module/auto_fight/workflow/WorkflowCheckCli.h"

#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <set>
#include <string>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <fcntl.h>
#include <io.h>
#endif

#include <nlohmann/json.hpp>

#include "cli/BAASCheckCommand.h"
#include "cli/BAASCliCore.h"
#include "cli/BAASCliHelpFormatter.h"
#include "module/auto_fight/workflow/WorkflowParser.h"
#include "module/auto_fight/workflow/WorkflowResources.h"

BAAS_NAMESPACE_BEGIN

namespace {

std::vector<std::string> extract_students(
        const WorkflowModel& model,
        const std::string& raw_text
)
{
    std::vector<std::string> ordered;
    std::set<std::string> seen;
    auto add_student = [&](const std::string& name) {
        if (name.empty() || name == "stu_h_bar") {
            return;
        }
        if (seen.insert(name).second) {
            ordered.push_back(name);
        }
    };

    if (model.formation.all_appeared_skills.has_value()) {
        for (const auto& name : *model.formation.all_appeared_skills) {
            add_student(name);
        }
    }
    if (model.formation.front.has_value()) {
        const auto& resources = workflow_resources();
        std::set<std::string> known_skills;
        for (const auto& [_, profile_skills] : resources.skills) {
            for (const auto& [skill_name, __] : profile_skills) {
                known_skills.insert(skill_name);
            }
        }
        for (const auto& name : *model.formation.front) {
            if (known_skills.empty() || known_skills.contains(name)) {
                add_student(name);
            }
        }
    }

    const nlohmann::json raw_doc = nlohmann::json::parse(raw_text, nullptr, false);
    if (raw_doc.is_object()) {
        const auto form_it = raw_doc.find("formation");
        if (form_it != raw_doc.end() && form_it->is_object()) {
            const auto back_it = form_it->find("back");
            if (back_it != form_it->end() && back_it->is_array()) {
                for (const auto& entry : *back_it) {
                    if (entry.is_string()) {
                        add_student(entry.get<std::string>());
                    }
                }
            }
        }
    }

    return ordered;
}

nlohmann::json serialize_diagnostic(const WorkflowErrors& err)
{
    return {
        {"severity", err.severity == DiagnosticSeverity::ERROR_DIAGNOSTIC ? "error" : "warning"},
        {"code", err.code},
        {"rule_id", err.rule_id},
        {"path", err.path},
        {"message", err.message},
        {"actual", err.actual.is_discarded() ? nlohmann::json(nullptr) : err.actual},
        {"expected", err.expected.is_discarded() ? nlohmann::json(nullptr) : err.expected},
        {"related_paths", err.related_paths},
        {"source_file", err.source_file},
        {"byte_offset", err.byte_offset.has_value()
                ? nlohmann::json(*err.byte_offset)
                : nlohmann::json(nullptr)},
    };
}

} // namespace

int run_workflow_check(
        const WorkflowCheckRunOptions& options,
        const std::string& baas_cpp_commit
)
{
#ifdef _WIN32
    (void)_setmode(_fileno(stdout), _O_BINARY);
#endif

    WorkflowParseErrorMode error_mode = WorkflowParseErrorMode::ALL;
    if (options.error_mode == "first") {
        error_mode = WorkflowParseErrorMode::FIRST;
    } else if (!options.error_mode.empty() && options.error_mode != "all") {
        std::cerr << "Invalid --error-mode value\n";
        return 1;
    }

    std::string raw_text;
    std::string source_name;
    if (options.use_stdin) {
#ifdef _WIN32
        (void)_setmode(_fileno(stdin), _O_BINARY);
#endif
        raw_text.assign(std::istreambuf_iterator<char>(std::cin), std::istreambuf_iterator<char>());
        if (std::cin.bad()) {
            std::cerr << "Failed to read workflow bytes from stdin.\n";
            return 1;
        }
        source_name = "<stdin>";
    } else {
        std::filesystem::path file_path;
        if (!baas_cli_try_utf8_to_path(options.workflow_file, file_path) || file_path.empty()) {
            std::cerr << "Invalid workflow file path.\n";
            return 1;
        }
        std::ifstream input(file_path, std::ios::binary);
        if (!input.is_open()) {
            std::cerr << "Cannot open workflow file: " << options.workflow_file << '\n';
            return 1;
        }
        raw_text.assign(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
        if (input.bad()) {
            std::cerr << "Failed to read workflow file: " << options.workflow_file << '\n';
            return 1;
        }
        source_name = options.workflow_file;
    }

    const WorkflowParseOptions parse_opts{
        .EmulatorServer = options.server,
        .EmulatorLanguage = options.language,
        .error_mode = error_mode,
    };

    WorkflowModel model = parse_workflow(raw_text, parse_opts);
    for (auto& err : model.Errors) {
        if (err.source_file.empty()) {
            err.source_file = source_name;
        }
    }

    nlohmann::json errors_json = nlohmann::json::array();
    for (const auto& err : model.Errors) {
        errors_json.push_back(serialize_diagnostic(err));
    }

    const bool has_errors = model.has_errors();
    const nlohmann::json report = {
        {"baas_cpp_commit", baas_cpp_commit.empty() ? std::string("unknown") : baas_cpp_commit},
        {"resource_identity", workflow_resources().identity},
        {"has_errors", has_errors},
        {"errors", std::move(errors_json)},
        {"extracted_summary", {
            {"battle_type", model.battle_type.value_or("")},
            {"yolo_model", model.yolo.has_value() ? model.yolo->model : std::string("")},
            {"state_count", model.states.size()},
            {"students", extract_students(model, raw_text)},
        }},
    };

    std::cout << report.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) << '\n';
    std::cout.flush();
    return has_errors ? 2 : 0;
}

int run_workflow_check_cli(
        const std::vector<std::string>& args,
        const std::string& baas_cpp_commit,
        const std::string& command_label
)
{
    const BAASCliParseResult parsed = baas_parse_standalone_check_args(args, command_label);
    if (parsed.is_help()) {
        BAASCliHelpFormatter::write_help(std::cout, parsed.help_text);
        return 0;
    }
    if (!parsed.ok()) {
        std::cerr << parsed.error_message << '\n';
        return 1;
    }

    BAASCheckOptions bound;
    std::string bind_err;
    if (!baas_bind_check_options(parsed, bound, bind_err)) {
        std::cerr << bind_err << '\n';
        return 1;
    }

    const WorkflowCheckRunOptions run_opts{
        .server = std::move(bound.server),
        .language = std::move(bound.language),
        .error_mode = std::move(bound.error_mode),
        .use_stdin = bound.use_stdin,
        .workflow_file = std::move(bound.workflow_file),
    };
    return run_workflow_check(run_opts, baas_cpp_commit);
}

BAAS_NAMESPACE_END
