#include "cli/CliParser.h"

#include <charconv>
#include <map>
#include <set>
#include <stdexcept>
#include <system_error>

BAAS_NAMESPACE_BEGIN

std::string CliRequest::value(const std::string& flag, const std::string& fallback) const
{
    const auto it = options.find(flag);
    return it == options.end() ? fallback : it->second;
}

int CliRequest::number(const std::string& flag, int fallback, int minimum, int maximum) const
{
    if (!options.contains(flag)) {
        return fallback;
    }
    const auto& text = options.at(flag);
    int number = 0;
    const auto end = text.data() + text.size();
    const auto parsed = std::from_chars(text.data(), end, number);
    if (parsed.ec != std::errc{} || parsed.ptr != end || number < minimum || number > maximum) {
        throw std::invalid_argument("Invalid value for " + flag);
    }
    return number;
}

void parse_cli(const std::vector<std::string>& arguments, CliRequest& request)
{
    using Command = CliCommand;
    static const std::map<std::string, Command> commands = {
        {"version", Command::VERSION}, {"--version", Command::VERSION}, {"-V", Command::VERSION},
        {"info", Command::INFO}, {"fight", Command::FIGHT}, {"mcp", Command::MCP},
        {"check", Command::CHECK}, {"ocr run", Command::OCR_RUN}, {"ocr test", Command::OCR_TEST},
        {"ocr serve", Command::OCR_SERVE}
    };
    static const std::set<std::string> switches = {
        "--json", "--single-line", "--skip-enter-fight", "--no-auth", "--require-auth", "--stdin"
    };
    static const std::map<Command, std::set<std::string>> valid = {
        {Command::VERSION, {"--json"}},
        {Command::INFO, {"--json", "--project-dir"}},
        {Command::FIGHT, {"--project-dir", "--run-config", "--workflow-name", "--workflow-file",
                         "--workflow-id", "--run-id", "--event-stream", "--parent-pid", "--skip-enter-fight",
                         "--ocr-server", "--runtime-file", "--log-mode", "--log-format"}},
        {Command::OCR_RUN, {"--json", "--project-dir", "--lang", "--image", "--gpu-id", "--single-line",
                            "--candidates", "--runtime-file", "--server-url"}},
        {Command::OCR_SERVE, {"--project-dir", "--host", "--port", "--no-auth", "--parent-pid",
                              "--max-queue", "--runtime-file", "--log-mode", "--log-format"}},
        {Command::OCR_TEST, {"--json", "--project-dir", "--lang", "--gpu-id"}}
    };
    request = {};
    if (arguments.size() <= 1 || arguments[1] == "--help" || arguments[1] == "-h") {
        return;
    }
    std::size_t start = 1;
    auto name = arguments[start];
    if (name == "ocr" && arguments.size() > 2) {
        name += " " + arguments[++start];
    }
    const auto command = commands.find(name);
    if (command != commands.end()) {
        request.command = command->second;
        ++start;
    } else if (name.starts_with("--")) {
        request.command = Command::FIGHT;
        request.legacy = true;
    } else {
        throw std::invalid_argument("Unknown command");
    }
    request.arguments.push_back(arguments.front());
    std::set<std::string> seen;
    for (auto i = start; i < arguments.size(); ++i) {
        const auto& flag = arguments[i];
        if (flag == "--mcp" || flag == "--check") {
            if (!request.legacy || request.command != Command::FIGHT) {
                throw std::invalid_argument("Exclusive mode conflict");
            }
            request.command = flag == "--mcp" ? Command::MCP : Command::CHECK;
            continue;
        }
        request.arguments.push_back(flag);
        if (flag == "--help" || flag == "-h") {
            if (request.command != Command::MCP && request.command != Command::CHECK) {
                request.command = Command::HELP;
                return;
            }
            continue;
        }
        if (!flag.starts_with("--")) {
            continue;
        }
        const auto key = flag.substr(0, flag.find('='));
        if (!seen.insert(key).second) {
            throw std::invalid_argument("Duplicate option: " + key);
        }
        if (switches.contains(flag) || key != flag) {
            request.options.emplace(flag, "");
            continue;
        }
        if (i + 1 >= arguments.size() || arguments[i + 1].empty() || arguments[i + 1].starts_with("--")) {
            throw std::invalid_argument("Missing value for " + flag);
        }
        request.arguments.push_back(arguments[++i]);
        request.options.emplace(flag, arguments[i]);
    }
    if (request.command == Command::CHECK || request.command == Command::MCP) {
        return;
    }
    std::size_t consumed = 1;
    for (const auto& [key, value] : request.options) {
        if (!valid.at(request.command).contains(key)) {
            throw std::invalid_argument("Unsupported option: " + key);
        }
        consumed += switches.contains(key) ? 1 : 2;
    }
    if (consumed != request.arguments.size()) {
        throw std::invalid_argument("Unexpected positional argument");
    }
    if (request.options.contains("--workflow-name") && request.options.contains("--workflow-file")) {
        throw std::invalid_argument("Specify only one workflow source");
    }
    request.number("--parent-pid", 0, 1, 2147483647);
    request.number("--gpu-id", -1, -1, 65535);
}

BAAS_NAMESPACE_END
