#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <fcntl.h>
#include <io.h>
#include <windows.h>
#include <shellapi.h>
#endif

#include <nlohmann/json.hpp>

#include "module/auto_fight/workflow/WorkflowFileParser.h"
#include "module/auto_fight/workflow/WorkflowParser.h"
#include "module/auto_fight/workflow/WorkflowResources.h"

#ifndef BAAS_GIT_COMMIT
#define BAAS_GIT_COMMIT "unknown"
#endif

namespace {

std::filesystem::path utf8_to_path(std::string_view utf8)
{
    const std::u8string_view u8(reinterpret_cast<const char8_t*>(utf8.data()), utf8.size());
    return std::filesystem::path(u8);
}

std::vector<std::string> collect_utf8_args(int argc, char** argv)
{
    std::vector<std::string> args;
#ifdef _WIN32
    int wargc = 0;
    LPWSTR* wargv = CommandLineToArgvW(GetCommandLineW(), &wargc);
    if (wargv != nullptr) {
        args.reserve(static_cast<std::size_t>(wargc));
        for (int i = 0; i < wargc; ++i) {
            const auto u8 = std::filesystem::path(wargv[i]).u8string();
            args.emplace_back(u8.begin(), u8.end());
        }
        LocalFree(wargv);
        return args;
    }
#endif
    args.reserve(static_cast<std::size_t>(argc));
    for (int i = 0; i < argc; ++i) {
        args.emplace_back(argv[i]);
    }
    return args;
}

struct CheckCliArgs {
    std::string server;
    std::string language;
    baas::WorkflowParseErrorMode error_mode = baas::WorkflowParseErrorMode::ALL;
    bool use_stdin = false;
    std::string file_arg;
    bool show_help = false;
};

void print_usage(std::ostream& out)
{
    out << "Usage: baas_workflow_check --server <CN|JP|Global> "
        << "--language <zh-cn|ja-jp|en-us|zh-tw|ko-kr> "
        << "[--error-mode all|first] [--stdin | <file>]\n";
}

CheckCliArgs parse_args(const std::vector<std::string>& args)
{
    CheckCliArgs out;
    auto require_value = [&](std::size_t& idx, const std::string& flag) -> const std::string& {
        if (idx + 1 >= args.size()) {
            throw std::invalid_argument("Missing value for " + flag);
        }
        return args[++idx];
    };

    for (std::size_t i = 1; i < args.size(); ++i) {
        const std::string& arg = args[i];
        if (arg == "--help" || arg == "-h") {
            out.show_help = true;
            return out;
        }
        if (arg == "--server") {
            out.server = require_value(i, arg);
        } else if (arg == "--language") {
            out.language = require_value(i, arg);
        } else if (arg == "--error-mode") {
            const std::string& mode = require_value(i, arg);
            if (mode == "all") {
                out.error_mode = baas::WorkflowParseErrorMode::ALL;
            } else if (mode == "first") {
                out.error_mode = baas::WorkflowParseErrorMode::FIRST;
            } else {
                throw std::invalid_argument("Invalid --error-mode value: " + mode);
            }
        } else if (arg == "--stdin") {
            out.use_stdin = true;
        } else if (!arg.empty() && arg[0] == '-') {
            throw std::invalid_argument("Unknown option: " + arg);
        } else if (out.file_arg.empty()) {
            out.file_arg = arg;
        } else {
            throw std::invalid_argument("Multiple input files specified: " + arg);
        }
    }

    if (out.server.empty() || out.language.empty()) {
        throw std::invalid_argument("Both --server and --language are required.");
    }
    if (out.use_stdin == !out.file_arg.empty()) {
        throw std::invalid_argument("Specify exactly one of --stdin or <file>.");
    }
    return out;
}

std::vector<std::string> extract_students(
        const baas::WorkflowModel& model,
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
        const auto& resources = baas::workflow_resources();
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

nlohmann::json serialize_diagnostic(const baas::WorkflowErrors& err)
{
    return {
        {"severity", err.severity == baas::DiagnosticSeverity::ERROR_DIAGNOSTIC ? "error" : "warning"},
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

int main(int argc, char** argv)
{
#ifdef _WIN32
    SetConsoleOutputCP(CP_UTF8);
    SetConsoleCP(CP_UTF8);
    (void)_setmode(_fileno(stdout), _O_BINARY);
#endif

    CheckCliArgs cli;
    try {
        cli = parse_args(collect_utf8_args(argc, argv));
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        print_usage(std::cerr);
        return 1;
    }

    if (cli.show_help) {
        print_usage(std::cout);
        return 0;
    }

    std::string raw_text;
    std::string source_name;
    if (cli.use_stdin) {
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
        const std::filesystem::path file_path = utf8_to_path(cli.file_arg);
        std::ifstream input(file_path, std::ios::binary);
        if (!input.is_open()) {
            std::cerr << "Cannot open workflow file: " << cli.file_arg << '\n';
            return 1;
        }
        raw_text.assign(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
        if (input.bad()) {
            std::cerr << "Failed to read workflow file: " << cli.file_arg << '\n';
            return 1;
        }
        source_name = cli.file_arg;
    }

    const baas::WorkflowParseOptions parse_opts{
        .EmulatorServer = cli.server,
        .EmulatorLanguage = cli.language,
        .error_mode = cli.error_mode,
    };

    baas::WorkflowModel model = baas::parse_workflow(raw_text, parse_opts);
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
        {"baas_cpp_commit", std::string(BAAS_GIT_COMMIT)},
        {"resource_identity", baas::workflow_resources().identity},
        {"has_errors", has_errors},
        {"errors", std::move(errors_json)},
        {"extracted_summary", {
            {"battle_type", model.battle_type.value_or("")},
            {"yolo_model", model.yolo.has_value() ? model.yolo->model : std::string("")},
            {"state_count", model.states.size()},
            {"students", extract_students(model, raw_text)},
        }},
    };

    std::cout << report.dump() << '\n';
    std::cout.flush();
    return has_errors ? 2 : 0;
}
