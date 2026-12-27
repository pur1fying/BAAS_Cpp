#include "config/BAASOcrRuntimeSettings.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <limits>
#include <string>
#include <system_error>

#include <nlohmann/json.hpp>

#include "BAASExceptions.h"
#include "log/BAASModuleLogger.h"
#include "utils/BAASTextUtil.h"

BAAS_NAMESPACE_BEGIN

namespace {

const auto kOcrSettingsLog = baas_get_logger("config.ocr_runtime_settings");
constexpr std::uintmax_t kMaxSettingsFileBytes = 1024U * 1024U;
constexpr int kMaxGpuId = 1024;
constexpr int kMaxOcrThreads = 1024;

bool is_valid_host_string(const std::string& host) noexcept
{
    if (host.empty()) {
        return false;
    }
    for (const char ch : host) {
        const unsigned char b = static_cast<unsigned char>(ch);
        if (b <= 0x20U || b == 0x7FU) {
            return false;
        }
    }
    return true;
}

class OcrSettingsSax final : public nlohmann::json::json_sax_t {
public:
    BAASOcrRuntimeSettings settings;
    std::string error_message;

    bool null() override { return check_root(); }
    bool number_float(number_float_t, const string_t&) override { return check_root(); }
    bool binary(binary_t&) override { return check_root(); }
    bool key(string_t& val) override
    {
        if (skip_depth_ == 0) {
            key_ = val;
        }
        return true;
    }

    bool boolean(bool val) override
    {
        if (!check_root()) {
            return false;
        }
        if (skip_depth_ == 0 && section_ == Section::OCR && key_ == "enable_cpu_memory_arena") {
            settings.enable_cpu_memory_arena = val;
        }
        return true;
    }

    bool number_integer(number_integer_t val) override
    {
        if (!check_root()) {
            return false;
        }
        apply_int(val);
        return true;
    }

    bool number_unsigned(number_unsigned_t val) override
    {
        if (!check_root()) {
            return false;
        }
        if (val <= static_cast<number_unsigned_t>((std::numeric_limits<int>::max)())) {
            apply_int(static_cast<number_integer_t>(val));
        }
        return true;
    }

    bool string(string_t& val) override
    {
        if (!check_root()) {
            return false;
        }
        if (skip_depth_ == 0 && section_ == Section::OCR_SERVER && key_ == "host" &&
            is_valid_host_string(val)) {
            settings.server.host = val;
        }
        return true;
    }

    bool start_object(std::size_t) override
    {
        if (!seen_root_) {
            seen_root_ = true;
            depth_ = 1;
            section_ = Section::ROOT;
            return true;
        }
        if (skip_depth_ > 0) {
            ++skip_depth_;
            return true;
        }
        ++depth_;
        if (depth_ == 2 && section_ == Section::ROOT) {
            if (key_ == "ocr") {
                section_ = Section::OCR;
            } else if (key_ == "log") {
                section_ = Section::LOG;
            } else {
                skip_depth_ = 1;
            }
        } else if (depth_ == 3 && section_ == Section::OCR && key_ == "server") {
            section_ = Section::OCR_SERVER;
        } else {
            skip_depth_ = 1;
        }
        key_.clear();
        return true;
    }

    bool end_object() override
    {
        if (skip_depth_ > 0) {
            if (--skip_depth_ == 0) {
                --depth_;
            }
            return true;
        }
        if (depth_ == 3 && section_ == Section::OCR_SERVER) {
            section_ = Section::OCR;
        } else if (depth_ == 2 && (section_ == Section::OCR || section_ == Section::LOG)) {
            section_ = Section::ROOT;
        }
        if (depth_ > 0) {
            --depth_;
        }
        key_.clear();
        return true;
    }

    bool start_array(std::size_t) override
    {
        if (!check_root()) {
            return false;
        }
        ++skip_depth_;
        return true;
    }

    bool end_array() override
    {
        if (skip_depth_ > 0) {
            --skip_depth_;
        }
        return true;
    }

    bool parse_error(std::size_t, const std::string&, const nlohmann::json::exception& ex) override
    {
        error_message = std::string("Invalid OCR runtime settings JSON: ") + ex.what();
        return false;
    }

private:
    enum class Section : std::uint8_t { ROOT = 0, OCR = 1, OCR_SERVER = 2, LOG = 3 };

    bool check_root()
    {
        if (!seen_root_) {
            error_message = "Invalid OCR runtime settings JSON: root must be an object";
            return false;
        }
        return true;
    }

    void apply_int(number_integer_t val) noexcept
    {
        if (skip_depth_ > 0 ||
            val < static_cast<number_integer_t>((std::numeric_limits<int>::min)()) ||
            val > static_cast<number_integer_t>((std::numeric_limits<int>::max)())) {
            return;
        }
        const int v = static_cast<int>(val);
        if (section_ == Section::OCR && key_ == "gpu_id" && v >= -1 && v <= kMaxGpuId) {
            settings.gpu_id = v;
        } else if (section_ == Section::OCR && key_ == "num_thread" && v >= 1 && v <= kMaxOcrThreads) {
            settings.num_thread = v;
        } else if (section_ == Section::OCR_SERVER && key_ == "port" && v >= 1 && v <= 65535) {
            settings.server.port = v;
        } else if (section_ == Section::LOG && key_ == "flush_interval" && v >= 0) {
            settings.log_flush_interval_ms = v;
        }
    }

    bool seen_root_ = false;
    std::size_t depth_ = 0;
    std::size_t skip_depth_ = 0;
    Section section_ = Section::ROOT;
    std::string key_;
};

bool try_load_file_single_stat(const std::filesystem::path& file_path, BAASOcrRuntimeSettings& out)
{
    if (file_path.empty()) {
        return false;
    }
    const auto fail = [&](const std::string& msg) -> void {
        throw ValueError(msg + ": " + BAASTextUtil::path_to_utf8(file_path));
    };
    std::error_code ec;
    const auto st = std::filesystem::status(file_path, ec);
    if (st.type() == std::filesystem::file_type::not_found &&
        (!ec || ec == std::errc::no_such_file_or_directory)) {
        return false;
    }
    if (ec) {
        fail("Failed to access OCR runtime settings file (" + ec.message() + ")");
    }
    if (st.type() != std::filesystem::file_type::regular) {
        fail("OCR runtime settings path is not a regular file");
    }
    const std::uintmax_t fbytes = std::filesystem::file_size(file_path, ec);
    if (ec) {
        fail("Failed to inspect OCR runtime settings file size");
    }
    if (fbytes > kMaxSettingsFileBytes) {
        fail("OCR runtime settings file exceeds 1 MiB size limit");
    }

    std::ifstream input(file_path, std::ios::in | std::ios::binary);
    if (!input.is_open()) {
        fail("Failed to open OCR runtime settings file");
    }
    std::string raw;
    raw.reserve(static_cast<std::size_t>(fbytes));
    std::array<char, 8192> chunk{};
    while (input) {
        const std::size_t remaining = (kMaxSettingsFileBytes + 1U) - raw.size();
        const std::size_t to_read = (std::min)(chunk.size(), remaining);
        input.read(chunk.data(), static_cast<std::streamsize>(to_read));
        if (input.bad()) {
            fail("Failed to read OCR runtime settings file");
        }
        const auto got = static_cast<std::size_t>(input.gcount());
        if (got == 0) {
            break;
        }
        raw.append(chunk.data(), got);
        if (raw.size() > kMaxSettingsFileBytes) {
            fail("OCR runtime settings file exceeds 1 MiB size limit");
        }
    }

    out = BAASOcrRuntimeSettings::load_from_json_string(raw);
    out.loaded_from = file_path;
    out.loaded_from_file = true;
    return true;
}

} // namespace

BAASOcrRuntimeSettings BAASOcrRuntimeSettings::load_from_json_string(const std::string& json_text)
{
    OcrSettingsSax sax;
    if (!nlohmann::json::sax_parse(json_text, &sax, nlohmann::json::input_format_t::json, false)) {
        throw ValueError(sax.error_message.empty()
                                 ? std::string("Invalid OCR runtime settings JSON")
                                 : sax.error_message);
    }
    return std::move(sax.settings);
}

BAASOcrRuntimeSettings BAASOcrRuntimeSettings::load_from_file(const std::filesystem::path& file_path)
{
    BAASOcrRuntimeSettings settings;
    (void)try_load_file_single_stat(file_path, settings);
    return settings;
}

BAASOcrRuntimeSettings BAASOcrRuntimeSettings::load_from_paths(const RuntimePaths& paths)
{
    BAASOcrRuntimeSettings settings;
    if (!paths.config_dir.empty() &&
        try_load_file_single_stat(paths.config_dir / "global_setting.json", settings)) {
        return settings;
    }
    if (!paths.resource_dir.empty() &&
        try_load_file_single_stat(paths.resource_dir / "global_setting.json", settings)) {
        return settings;
    }
    return settings;
}

BAASOcrRuntimeSettings BAASOcrRuntimeSettings::load_or_default(const RuntimePaths& paths) noexcept
{
    try {
        return load_from_paths(paths);
    } catch (const std::exception& err) {
        try {
            BAAS_LOG_WARN(kOcrSettingsLog, "ocr_settings.fallback_defaults", "error", err.what());
        } catch (...) {
        }
        return BAASOcrRuntimeSettings{};
    } catch (...) {
        try {
            BAAS_LOG_WARN(kOcrSettingsLog, "ocr_settings.fallback_defaults", "error", "unknown");
        } catch (...) {
        }
        return BAASOcrRuntimeSettings{};
    }
}

BAAS_NAMESPACE_END
