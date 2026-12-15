#ifndef BAAS_CPP_BAASLOGGER_H_
#define BAAS_CPP_BAASLOGGER_H_

#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <spdlog/sinks/basic_file_sink.h>
#include <spdlog/sinks/stdout_color_sinks.h>
#include <spdlog/spdlog.h>

#include "core_defines.h"
#include "utils/BAASStringUtil.h"

BAAS_NAMESPACE_BEGIN

extern const std::string BAAS_LOGGER_HR_LINE;

extern const std::string BAAS_LOGGER_DIVIDER_LINE;

void gen_hr_msg(
        const std::string& msg,
        std::string& out
);

enum class LoggerMode {
    CONSOLE_AND_FILE,
    FILE_ONLY,
    STDERR_ONLY,
    NULL_SINK
};

enum class LogFormat {
    TEXT,
    JSONL
};

class BAASLogger {
public:
    explicit BAASLogger(
            LoggerMode mode,
            const std::string& logger_name = "custom"
    );

    ~BAASLogger();

    BAASLogger(const BAASLogger&) = delete;
    BAASLogger& operator=(const BAASLogger&) = delete;

    static std::string current_time_string();

    static void set_global_mode(LoggerMode mode);

    static void set_format(LogFormat format, const std::string& module, const std::string& run_id);

    static LoggerMode get_global_mode() noexcept;

    static BAASLogger* getGlobalLogger();

    static BAASLogger* get(const std::string& name);

    static void shutdown_all() noexcept;

    static void clearLogData();

    [[nodiscard]] static std::filesystem::path get_folder_path();

    [[nodiscard]] LoggerMode mode() const noexcept
    {
        return mode_;
    }

    inline void flush()
    {
        if ((enable & 0b1) && consoleLogger) {
            consoleLogger->flush();
        }
        if ((enable & 0b10) && fileLogger) {
            fileLogger->flush();
        }
    }

    inline void Path(
            const std::filesystem::path& path,
            int level = 2
    )
    {
#ifdef _WIN32
        std::string message;
        BAASStringUtil::wstr2str(path.wstring(), message);
        _out(message, level);
#else
        _out(path.string(), level);
#endif
    }

    inline void BAASLine()
    {
        if ((enable & 0b1) && consoleLogger) {
            consoleLogger->info(BAAS_LOGGER_DIVIDER_LINE);
        }
        if ((enable & 0b10) && fileLogger) {
            fileLogger->info(BAAS_LOGGER_DIVIDER_LINE);
        }
    }

    inline void BAASTrace(const std::string& message)
    {
        if ((enable & 0b1) && consoleLogger) {
            consoleLogger->trace(message);
        }
        if ((enable & 0b10) && fileLogger) {
            fileLogger->trace(message);
        }
    }

    inline void BAASTrance(const std::string& message)
    {
        BAASTrace(message);
    }

    inline void BAASTrance(const std::vector<std::string>& messages)
    {
        for (const auto& message : messages) {
            BAASTrace(message);
        }
    }

    inline void BAASDebug(const std::string& message)
    {
        if ((enable & 0b1) && consoleLogger) {
            consoleLogger->debug(message);
        }
        if ((enable & 0b10) && fileLogger) {
            fileLogger->debug(message);
        }
    }

    inline void BAASDebug(const std::vector<std::string>& messages)
    {
        for (const auto& message : messages) {
            BAASDebug(message);
        }
    }

    inline void BAASWarn(const std::string& message)
    {
        if ((enable & 0b1) && consoleLogger) {
            consoleLogger->warn(message);
        }
        if ((enable & 0b10) && fileLogger) {
            fileLogger->warn(message);
        }
    }

    inline void BAASWarn(const std::vector<std::string>& messages)
    {
        for (const auto& message : messages) {
            BAASWarn(message);
        }
    }

    inline void BAASInfo(const std::string& message)
    {
        if ((enable & 0b1) && consoleLogger) {
            consoleLogger->info(message);
        }
        if ((enable & 0b10) && fileLogger) {
            fileLogger->info(message);
        }
    }

    inline void BAASInfo(const std::vector<std::string>& messages)
    {
        for (const auto& message : messages) {
            BAASInfo(message);
        }
    }

    inline void BAASError(const std::string& message)
    {
        if ((enable & 0b1) && consoleLogger) {
            consoleLogger->error(message);
        }
        if ((enable & 0b10) && fileLogger) {
            fileLogger->error(message);
        }
    }

    inline void BAASError(const std::vector<std::string>& messages)
    {
        for (const auto& message : messages) {
            BAASError(message);
        }
    }

    inline void BAASCritical(const std::string& message)
    {
        if ((enable & 0b1) && consoleLogger) {
            consoleLogger->critical(message);
        }
        if ((enable & 0b10) && fileLogger) {
            fileLogger->critical(message);
        }
    }

    inline void BAASCritical(const std::vector<std::string>& messages)
    {
        for (const auto& message : messages) {
            BAASCritical(message);
        }
    }

    inline void hr(const std::string& message)
    {
        std::string msg;
        gen_hr_msg(message, msg);
        if ((enable & 0b1) && consoleLogger) {
            consoleLogger->info(BAAS_LOGGER_HR_LINE);
            consoleLogger->info(msg);
            consoleLogger->info(BAAS_LOGGER_HR_LINE);
        }
        if ((enable & 0b10) && fileLogger) {
            fileLogger->info(BAAS_LOGGER_HR_LINE);
            fileLogger->info(msg);
            fileLogger->info(BAAS_LOGGER_HR_LINE);
        }
    }

    inline void sub_title(const std::string& message)
    {
        std::string msg = "<<< " + message + " >>>";
        if ((enable & 0b1) && consoleLogger) {
            consoleLogger->info(msg);
        }
        if ((enable & 0b10) && fileLogger) {
            fileLogger->info(msg);
        }
    }

    inline void set_enable(std::uint8_t enable_mask) noexcept
    {
        this->enable = enable_mask;
    }

    inline void _out(
            const std::string& message,
            int level
    )
    {
        switch (level) {
            case 0:
                BAASTrace(message);
                break;
            case 1:
                BAASDebug(message);
                break;
            case 2:
                BAASInfo(message);
                break;
            case 3:
                BAASWarn(message);
                break;
            case 4:
                BAASError(message);
                break;
            case 5:
                BAASCritical(message);
                break;
            default:
                break;
        }
    }

private:
    explicit BAASLogger(
            const std::string& name,
            bool is_global_instance,
            LoggerMode mode
    );

    static void ensure_log_folder_unlocked();

    LoggerMode mode_ = LoggerMode::CONSOLE_AND_FILE;
    std::string filename;
    std::shared_ptr<spdlog::logger> consoleLogger;
    std::shared_ptr<spdlog::logger> fileLogger;
    std::uint8_t enable = 0;

    static std::mutex logger_mutex;
    static LoggerMode global_mode;
    static std::filesystem::path folder_path;
    static std::unique_ptr<BAASLogger> global_logger;
    static std::map<std::string, std::unique_ptr<BAASLogger>> instances;
};

using GlobalLogger = BAASLogger;

extern BAASLogger* BAASGlobalLogger;

BAAS_NAMESPACE_END

#endif // BAAS_CPP_BAASLOGGER_H_
