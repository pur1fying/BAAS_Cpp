#include "config/BAASOcrRuntimeSettings.h"

#include <cstdint>
#include <fstream>
#include <limits>
#include <sstream>
#include <system_error>

#include <nlohmann/json.hpp>

#include "BAASExceptions.h"
#include "log/BAASModuleLogger.h"
#include "utils/BAASTextUtil.h"

BAAS_NAMESPACE_BEGIN

namespace {

const auto kOcrSettingsLog = baas_get_logger("config.ocr_runtime_settings");

int read_int_or(
        const nlohmann::json& obj,
        const char* key,
        int fallback
) noexcept
{
    const auto it = obj.find(key);
    if (it == obj.end() || !it->is_number_integer()) {
        return fallback;
    }
    if (it->is_number_unsigned()) {
        const auto u = it->get<std::uint64_t>();
        if (u > static_cast<std::uint64_t>((std::numeric_limits<int>::max)())) {
            return fallback;
        }
        return static_cast<int>(u);
    }
    const auto v = it->get<std::int64_t>();
    if (v < static_cast<std::int64_t>((std::numeric_limits<int>::min)()) ||
        v > static_cast<std::int64_t>((std::numeric_limits<int>::max)())) {
        return fallback;
    }
    return static_cast<int>(v);
}

bool read_bool_or(
        const nlohmann::json& obj,
        const char* key,
        bool fallback
) noexcept
{
    const auto it = obj.find(key);
    if (it != obj.end() && it->is_boolean()) {
        return it->get<bool>();
    }
    return fallback;
}

std::string read_string_or(
        const nlohmann::json& obj,
        const char* key,
        const std::string& fallback
)
{
    const auto it = obj.find(key);
    if (it != obj.end() && it->is_string()) {
        return it->get<std::string>();
    }
    return fallback;
}

} // namespace

BAASOcrRuntimeSettings BAASOcrRuntimeSettings::load_from_json_string(const std::string& json_text)
{
    nlohmann::json parsed;
    try {
        parsed = nlohmann::json::parse(json_text);
    } catch (const nlohmann::json::exception& err) {
        throw ValueError(std::string("Invalid OCR runtime settings JSON: ") + err.what());
    }
    if (!parsed.is_object()) {
        throw ValueError("Invalid OCR runtime settings JSON: root must be an object");
    }

    BAASOcrRuntimeSettings out;
    const auto ocr_it = parsed.find("ocr");
    if (ocr_it != parsed.end() && ocr_it->is_object()) {
        const nlohmann::json& ocr = *ocr_it;
        out.gpu_id = read_int_or(ocr, "gpu_id", out.gpu_id);
        const int threads = read_int_or(ocr, "num_thread", out.num_thread);
        if (threads >= 1) {
            out.num_thread = threads;
        }
        out.enable_cpu_memory_arena =
                read_bool_or(ocr, "enable_cpu_memory_arena", out.enable_cpu_memory_arena);

        const auto server_it = ocr.find("server");
        if (server_it != ocr.end() && server_it->is_object()) {
            const nlohmann::json& server = *server_it;
            const std::string host = read_string_or(server, "host", out.server.host);
            if (!host.empty()) {
                out.server.host = host;
            }
            const int port = read_int_or(server, "port", out.server.port);
            if (port >= 1 && port <= 65535) {
                out.server.port = port;
            }
        }
    }

    const auto log_it = parsed.find("log");
    if (log_it != parsed.end() && log_it->is_object()) {
        const int flush_ms = read_int_or(*log_it, "flush_interval", out.log_flush_interval_ms);
        if (flush_ms >= 0) {
            out.log_flush_interval_ms = flush_ms;
        }
    }

    return out;
}

BAASOcrRuntimeSettings BAASOcrRuntimeSettings::load_from_file(const std::filesystem::path& file_path)
{
    std::error_code ec;
    if (file_path.empty() || !std::filesystem::exists(file_path, ec) || ec) {
        return BAASOcrRuntimeSettings{};
    }
    if (!std::filesystem::is_regular_file(file_path, ec) || ec) {
        throw ValueError(
                "OCR runtime settings path is not a regular file: " +
                BAASTextUtil::path_to_utf8(file_path)
        );
    }

    std::ifstream input(file_path, std::ios::in | std::ios::binary);
    if (!input.is_open()) {
        throw ValueError(
                "Failed to open OCR runtime settings file: " +
                BAASTextUtil::path_to_utf8(file_path)
        );
    }
    std::ostringstream buffer;
    buffer << input.rdbuf();
    if (input.bad()) {
        throw ValueError(
                "Failed to read OCR runtime settings file: " +
                BAASTextUtil::path_to_utf8(file_path)
        );
    }

    BAASOcrRuntimeSettings settings = load_from_json_string(buffer.str());
    settings.loaded_from = file_path;
    settings.loaded_from_file = true;
    return settings;
}

BAASOcrRuntimeSettings BAASOcrRuntimeSettings::load_from_paths(const RuntimePaths& paths)
{
    std::error_code ec;
    const std::filesystem::path config_file = paths.config_dir / "global_setting.json";
    if (!paths.config_dir.empty() && std::filesystem::exists(config_file, ec) && !ec) {
        return load_from_file(config_file);
    }

    ec.clear();
    const std::filesystem::path resource_file = paths.resource_dir / "global_setting.json";
    if (!paths.resource_dir.empty() && std::filesystem::exists(resource_file, ec) && !ec) {
        return load_from_file(resource_file);
    }

    return BAASOcrRuntimeSettings{};
}

BAASOcrRuntimeSettings BAASOcrRuntimeSettings::load_or_default(const RuntimePaths& paths) noexcept
{
    try {
        return load_from_paths(paths);
    } catch (const std::exception& err) {
        BAAS_LOG_WARN(kOcrSettingsLog, "ocr_settings.fallback_defaults", "error", err.what());
        return BAASOcrRuntimeSettings{};
    } catch (...) {
        BAAS_LOG_WARN(kOcrSettingsLog, "ocr_settings.fallback_defaults", "error", "unknown");
        return BAASOcrRuntimeSettings{};
    }
}

BAAS_NAMESPACE_END
