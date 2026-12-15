#include "BAASLogger.h"

#include <algorithm>
#include <chrono>
#include <ctime>
#include <iomanip>
#include <sstream>

#include <nlohmann/json.hpp>
#include <spdlog/sinks/rotating_file_sink.h>
#include <spdlog/sinks/null_sink.h>

#include "BAASExceptions.h"
#include "BAASGlobals.h"

BAAS_NAMESPACE_BEGIN

std::mutex BAASLogger::logger_mutex;
LoggerMode BAASLogger::global_mode = LoggerMode::CONSOLE_AND_FILE;
std::filesystem::path BAASLogger::folder_path;
std::unique_ptr<BAASLogger> BAASLogger::global_logger;
std::map<std::string, std::unique_ptr<BAASLogger>> BAASLogger::instances;

BAASLogger* BAASGlobalLogger = nullptr;

const std::string BAAS_LOGGER_HR_LINE = std::string(80, '-');
const std::string BAAS_LOGGER_DIVIDER_LINE = std::string(80, '=');

namespace {

LogFormat output_format = LogFormat::TEXT;
std::string log_module;
std::string log_run;

class JsonFormatter final : public spdlog::formatter {
public:
    void format(const spdlog::details::log_msg& message, spdlog::memory_buf_t& buffer) override
    {
        const auto timestamp = std::chrono::duration_cast<std::chrono::milliseconds>(
                message.time.time_since_epoch()).count();
        const auto level = spdlog::level::to_string_view(message.level);
        const auto pid = spdlog::details::os::pid();
        const nlohmann::json record = {
            {"source", "baas_cpp"}, {"timestamp", timestamp},
            {"level", std::string(level.data(), level.size())}, {"module", log_module},
            {"session_id", std::to_string(pid)}, {"run_id", log_run}, {"pid", pid},
            {"message", std::string(message.payload.data(), message.payload.size())},
            {"fields", nlohmann::json::object()}
        };
        auto line = record.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
        line.push_back('\n');
        buffer.append(line.data(), line.data() + line.size());
    }

    std::unique_ptr<spdlog::formatter> clone() const override
    {
        return std::make_unique<JsonFormatter>();
    }
};

constexpr const char* kLogPattern = "[%Y-%m-%d %H:%M:%S.%e] [%l] %v";

void configure_spdlog_instance(const std::shared_ptr<spdlog::logger>& logger_ptr)
{
    if (!logger_ptr) {
        return;
    }
    if (output_format == LogFormat::JSONL) {
        logger_ptr->set_formatter(std::make_unique<JsonFormatter>());
    } else {
        logger_ptr->set_pattern(kLogPattern);
    }
    logger_ptr->set_level(spdlog::level::debug);
}

} // namespace

std::string BAASLogger::current_time_string()
{
    auto now = std::chrono::system_clock::now();
    std::time_t time_val = std::chrono::system_clock::to_time_t(now);
    std::tm local_time{};
#ifdef _WIN32
    localtime_s(&local_time, &time_val);
#else
    localtime_r(&time_val, &local_time);
#endif
    std::ostringstream oss;
    oss << std::put_time(&local_time, "%Y-%m-%d_%H.%M.%S");
    std::string formatted = oss.str();
    CURRENT_TIME_STRING = formatted;
    return formatted;
}

void gen_hr_msg(
        const std::string& msg,
        std::string& out
)
{
    const int msg_len = static_cast<int>(msg.length());
    const int left_space_len = std::max(0, (80 - 2 - msg_len) / 2);
    const int right_space_len = std::max(0, 80 - msg_len - left_space_len - 2);
    out = "|" + std::string(static_cast<std::size_t>(left_space_len), ' ') +
          msg +
          std::string(static_cast<std::size_t>(right_space_len), ' ') + "|";
}

void BAASLogger::set_format(LogFormat format, const std::string& module, const std::string& run_id)
{
    std::lock_guard lock(logger_mutex);
    output_format = format;
    log_module = module;
    log_run = run_id;
}

void BAASLogger::set_global_mode(LoggerMode mode)
{
    std::lock_guard<std::mutex> lock(logger_mutex);
    if (global_mode == mode && global_logger != nullptr) {
        return;
    }
    global_mode = mode;
    instances.clear();
    if (global_logger != nullptr) {
        global_logger.reset(new BAASLogger("global", true, global_mode));
        BAASGlobalLogger = global_logger.get();
    }
}

LoggerMode BAASLogger::get_global_mode() noexcept
{
    std::lock_guard<std::mutex> lock(logger_mutex);
    return global_mode;
}

std::filesystem::path BAASLogger::get_folder_path()
{
    std::lock_guard<std::mutex> lock(logger_mutex);
    return folder_path;
}

void BAASLogger::ensure_log_folder_unlocked()
{
    if (!folder_path.empty() && std::filesystem::exists(folder_path)) {
        return;
    }
    const std::filesystem::path output_root =
            BAAS_OUTPUT_DIR.empty() ? std::filesystem::path("output") : BAAS_OUTPUT_DIR;
    folder_path = output_root / (current_time_string() + "-" + std::to_string(spdlog::details::os::pid()));
    std::filesystem::create_directories(folder_path);
}

BAASLogger* BAASLogger::getGlobalLogger()
{
    std::lock_guard<std::mutex> lock(logger_mutex);
    if (global_logger == nullptr) {
        global_logger.reset(new BAASLogger("global", true, global_mode));
        BAASGlobalLogger = global_logger.get();
    }
    return global_logger.get();
}

BAASLogger* BAASLogger::get(const std::string& name)
{
    std::lock_guard<std::mutex> lock(logger_mutex);
    auto it = instances.find(name);
    if (it != instances.end()) {
        return it->second.get();
    }
    std::unique_ptr<BAASLogger> created(new BAASLogger(name, false, global_mode));
    BAASLogger* raw_ptr = created.get();
    instances.emplace(name, std::move(created));
    return raw_ptr;
}

void BAASLogger::shutdown_all() noexcept
{
    std::lock_guard<std::mutex> lock(logger_mutex);
    instances.clear();
    global_logger.reset();
    BAASGlobalLogger = nullptr;
}

void BAASLogger::clearLogData()
{
    if (BAAS_OUTPUT_DIR.empty() || !std::filesystem::exists(BAAS_OUTPUT_DIR)) {
        return;
    }
    const std::filesystem::path active_folder = get_folder_path();
    for (const auto& entry : std::filesystem::directory_iterator(BAAS_OUTPUT_DIR)) {
        if (entry.is_directory() && entry.path() != active_folder) {
            if (BAASGlobalLogger != nullptr) {
                BAASGlobalLogger->BAASInfo("Remove folder : [ " + entry.path().string() + " ].");
            }
            std::filesystem::remove_all(entry.path());
        }
    }
}

BAASLogger::BAASLogger(
        LoggerMode mode,
        const std::string& logger_name
)
    : BAASLogger(logger_name, false, mode)
{
}

BAASLogger::BAASLogger(
        const std::string& name,
        bool is_global_instance,
        LoggerMode mode
)
    : mode_(mode)
{
    try {
        if (mode_ == LoggerMode::NULL_SINK) {
            enable = 0b00;
            return;
        }

        if (mode_ == LoggerMode::STDERR_ONLY) {
            enable = 0b01;
            auto stderr_sink = std::make_shared<spdlog::sinks::stderr_color_sink_mt>();
            consoleLogger = std::make_shared<spdlog::logger>(name + "_stderr", std::move(stderr_sink));
            configure_spdlog_instance(consoleLogger);
            return;
        }

        enable = mode_ == LoggerMode::FILE_ONLY ? 0b10 : 0b11;
        ensure_log_folder_unlocked();
        if (mode_ != LoggerMode::FILE_ONLY) {
            auto sink = std::make_shared<spdlog::sinks::stdout_color_sink_mt>();
            const auto console_name = is_global_instance ? "console" : (name + "_console");
            consoleLogger = std::make_shared<spdlog::logger>(console_name, std::move(sink));
            configure_spdlog_instance(consoleLogger);
        }
        filename = is_global_instance ? "global_log.txt" : (name + ".txt");
        if (output_format == LogFormat::JSONL) {
            filename = "baas-cpp-" + log_module + (is_global_instance ? "" : "-" + name) + ".jsonl";
        }
        const auto log_file_path = folder_path / utf8_to_path(filename).filename();
        auto file_sink = std::make_shared<spdlog::sinks::rotating_file_sink_mt>(
                log_file_path.native(), 10 * 1024 * 1024, 4);
        const std::string file_logger_name = is_global_instance ? "file_logger" : (name + "_file_logger");
        fileLogger = std::make_shared<spdlog::logger>(file_logger_name, std::move(file_sink));
        configure_spdlog_instance(fileLogger);

        fileLogger->flush_on(spdlog::level::warn);
    } catch (const spdlog::spdlog_ex& ex) {
        throw RuntimeError("Logger Init Failed : " + std::string(ex.what()));
    }
}

BAASLogger::~BAASLogger()
{
    flush();
    if (fileLogger) {
        fileLogger.reset();
    }
    consoleLogger.reset();
    if (BAASGlobalLogger == this) {
        BAASGlobalLogger = nullptr;
    }
}

BAAS_NAMESPACE_END
