#include "module/auto_fight/workflow/WorkflowCheckCli.h"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <fcntl.h>
#include <io.h>
#endif

#include <algorithm>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <set>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "cli/BAASCheckCommand.h"
#include "cli/BAASCliArgs.h"
#include "cli/BAASCliHelpFormatter.h"
#include "module/auto_fight/workflow/WorkflowParser.h"
#include "module/auto_fight/workflow/WorkflowResources.h"

BAAS_NAMESPACE_BEGIN

namespace {

// Zero-DOM SAX extractor for top-level formation.back strings without a 2nd full JSON parse.
struct FormationBackSax : nlohmann::json::json_sax_t {
    std::vector<std::string> back_students;
    std::size_t depth = 0;
    bool next_formation = false;
    bool in_formation = false;
    bool next_back = false;
    bool in_back = false;

    bool clear() noexcept { next_formation = false; next_back = false; return true; }
    bool null() override { return clear(); }
    bool boolean(bool) override { return clear(); }
    bool number_integer(number_integer_t) override { return clear(); }
    bool number_unsigned(number_unsigned_t) override { return clear(); }
    bool number_float(number_float_t, const string_t&) override { return clear(); }
    bool binary(binary_t&) override { return clear(); }
    bool parse_error(std::size_t, const std::string&, const nlohmann::json::exception&) override { return false; }

    bool string(string_t& val) override
    {
        if (depth == 3 && in_back) {
            back_students.push_back(val);
        }
        return clear();
    }

    bool start_object(std::size_t) override
    {
        if (depth == 1 && next_formation) {
            in_formation = true;
        }
        ++depth;
        return clear();
    }

    bool end_object() override
    {
        if (depth == 2 && in_formation) {
            in_formation = false;
        }
        if (depth > 0) {
            --depth;
        }
        return true;
    }

    bool start_array(std::size_t) override
    {
        if (depth == 2 && in_formation && next_back) {
            in_back = true;
        }
        ++depth;
        return clear();
    }

    bool end_array() override
    {
        if (depth == 3 && in_back) {
            in_back = false;
        }
        if (depth > 0) {
            --depth;
        }
        return true;
    }

    bool key(string_t& val) override
    {
        if (depth == 1) {
            next_formation = (val == "formation");
            if (next_formation) {
                back_students.clear();
            }
        } else if (depth == 2 && in_formation) {
            next_back = (val == "back");
            if (next_back) {
                back_students.clear();
            }
        }
        return true;
    }
};

std::vector<std::string> extract_students(const WorkflowModel& model, const std::string& raw_text)
{
    std::vector<std::string> ordered;
    std::set<std::string> seen;
    auto add_student = [&](const std::string& name) {
        if (!name.empty() && name != "stu_h_bar" && seen.insert(name).second) {
            ordered.push_back(name);
        }
    };

    if (model.formation.all_appeared_skills.has_value()) {
        for (const auto& name : *model.formation.all_appeared_skills) {
            add_student(name);
        }
    }
    if (model.formation.front.has_value() && !model.formation.front->empty()) {
        const auto& skills = workflow_resources().skills;
        const bool has_known = std::any_of(skills.begin(), skills.end(),
                [](const auto& e) { return !e.second.empty(); });
        for (const auto& name : *model.formation.front) {
            if (!has_known || std::any_of(skills.begin(), skills.end(),
                    [&](const auto& e) { return e.second.contains(name); })) {
                add_student(name);
            }
        }
    }
    if (!raw_text.empty()) {
        FormationBackSax sax;
        if (nlohmann::json::sax_parse(raw_text, &sax, nlohmann::json::input_format_t::json, false)) {
            for (const std::string& name : sax.back_students) {
                add_student(name);
            }
        }
    }
    return ordered;
}

nlohmann::json serialize_diagnostic(const WorkflowErrors& err)
{
    return {
        {"severity", err.severity == DiagnosticSeverity::ERROR_DIAGNOSTIC ? "error" : "warning"},
        {"code", err.code}, {"rule_id", err.rule_id}, {"path", err.path}, {"message", err.message},
        {"actual", err.actual.is_discarded() ? nlohmann::json(nullptr) : err.actual},
        {"expected", err.expected.is_discarded() ? nlohmann::json(nullptr) : err.expected},
        {"related_paths", err.related_paths}, {"source_file", err.source_file},
        {"byte_offset", err.byte_offset.has_value() ? nlohmann::json(*err.byte_offset) : nlohmann::json(nullptr)}
    };
}

} // namespace

int run_workflow_check(const WorkflowCheckRunOptions& options, const std::string& baas_cpp_commit)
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

    WorkflowModel model = parse_workflow(raw_text, {options.server, options.language, error_mode});
    nlohmann::json errors_json = nlohmann::json::array();
    for (auto& err : model.Errors) {
        if (err.source_file.empty()) {
            err.source_file = source_name;
        }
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
            {"students", extract_students(model, raw_text)}
        }}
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
    return run_workflow_check(bound, baas_cpp_commit);
}

BAAS_NAMESPACE_END
