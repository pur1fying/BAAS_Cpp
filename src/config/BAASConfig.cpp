#include "config/BAASConfig.h"

#include <charconv>
#include <cstddef>
#include <fstream>
#include <string>

#include "BAASGlobals.h"
#include "log/BAASModuleLogger.h"

BAAS_NAMESPACE_BEGIN

namespace {

const auto kLog = baas_get_logger("config");

bool parse_rfc6901_array_index(
        const std::string& token,
        std::size_t& out_index
) noexcept
{
    if (token.empty()) {
        return false;
    }
    if (token.size() > 1 && token[0] == '0') {
        return false;
    }
    if (token[0] < '0' || token[0] > '9') {
        return false;
    }
    std::size_t value = 0;
    const char* const begin = token.data();
    const char* const end = begin + token.size();
    const auto [ptr, ec] = std::from_chars(begin, end, value);
    if (ec != std::errc{} || ptr != end) {
        return false;
    }
    out_index = value;
    return true;
}

} // namespace

BAASConfig::BAASConfig(const nlohmann::json& j)
    : config(j)
{
}

BAASConfig::BAASConfig(
        const std::filesystem::path& file_path,
        bool create
)
    : path(file_path)
{
    if (std::filesystem::exists(path)) {
        try {
            std::ifstream file(path);
            config = nlohmann::json::parse(file);
            BAAS_LOG_DEBUG(kLog, "config.loaded", "path", path);
        } catch (const nlohmann::json::parse_error& e) {
            BAAS_LOG_ERROR(kLog, "config.parse_error", "path", path, "error", e.what());
            throw ValueError(
                    "Config parse error in [ " + BAASTextUtil::path_to_utf8(path) + " ] : " + std::string(e.what())
            );
        }
    } else {
        if (create) {
            BAAS_LOG_INFO(kLog, "config.creating", "path", path);
            if (path.has_parent_path()) {
                std::filesystem::create_directories(path.parent_path());
            }
            config = nlohmann::json::object();
            std::ofstream ofs(path);
            ofs << "{}";
            return;
        }
        BAAS_LOG_WARN(kLog, "config.not_exist", "path", path, "create", create);
        throw PathError("Config file not exist : [ " + BAASTextUtil::path_to_utf8(path) + " ]");
    }
}

BAASConfig::BAASConfig(int type_id)
{
    path = BAAS_PROJECT_DIR / "resource";
    switch (type_id) {
        case CONFIG_TYPE_STATIC_CONFIG:
            path /= "static.json";
            break;
        case CONFIG_TYPE_DEFAULT_CONFIG:
            path /= "default_config.json";
            break;
        case CONFIG_TYPE_CONFIG_NAME_CHANGE:
            path /= "config_name_change.json";
            break;
        default:
            throw ValueError("Invalid config type : [ " + std::to_string(type_id) + " ].");
    }
    if (std::filesystem::exists(path)) {
        try {
            std::ifstream file(path);
            config = nlohmann::json::parse(file);
            BAAS_LOG_DEBUG(kLog, "config.loaded", "path", path, "type_id", type_id);
        } catch (const nlohmann::json::parse_error& e) {
            BAAS_LOG_ERROR(kLog, "config.parse_error", "path", path, "type_id", type_id, "error", e.what());
            throw ValueError(
                    "Config parse error in [ " + BAASTextUtil::path_to_utf8(path) + " ] : " + std::string(e.what())
            );
        }
    } else {
        BAAS_LOG_WARN(kLog, "config.not_exist", "path", path, "type_id", type_id);
        throw PathError("Config file not exist : [ " + BAASTextUtil::path_to_utf8(path) + " ]");
    }
}

BAASConfig::BAASConfig(const std::filesystem::path& rel_path)
{
    _check_p(rel_path);
    _init_config();
}

BAASConfig::BAASConfig(const std::string& rel_path)
    : BAASConfig(BAASTextUtil::utf8_to_path(rel_path))
{
}

void BAASConfig::save()
{
    if (path.empty()) {
        throw PathError("Cannot save config with an empty path.");
    }
    if (path.has_parent_path() && !std::filesystem::exists(path.parent_path())) {
        std::filesystem::create_directories(path.parent_path());
    }
    std::ofstream file(path, std::ios::out | std::ios::trunc);
    if (!file.is_open()) {
        throw PathError("Failed to open config file for writing : [ " + BAASTextUtil::path_to_utf8(path) + " ]");
    }
    file << config.dump(4);
}

void BAASConfig::remove(const std::string& key)
{
    if (key.empty()) {
        throw_key_error("Key cannot be empty.");
    }
    if (key[0] != '/') {
        auto it = findByKey(key);
        config.erase(it);
        return;
    }

    nlohmann::json::json_pointer ptr;
    try {
        ptr = nlohmann::json::json_pointer(key);
    } catch (const nlohmann::json::parse_error& e) {
        throw_key_error("Key [ " + key + " ] invalid pointer : " + std::string(e.what()));
    }
    if (ptr.empty()) {
        throw_key_error("Key [ " + key + " ] cannot remove root.");
    }

    const std::string leaf = ptr.back();
    const nlohmann::json::json_pointer parent = ptr.parent_pointer();
    nlohmann::json* tar = nullptr;
    try {
        tar = parent.empty() ? &config : &config.at(parent);
    } catch (const std::exception&) {
        throw_key_error("Key [ " + key + " ] not found.");
    }

    if (tar->is_object()) {
        auto it = tar->find(leaf);
        if (it == tar->end()) {
            throw_key_error("Key [ " + key + " ] not found.");
        }
        tar->erase(it);
    } else if (tar->is_array()) {
        std::size_t idx = 0;
        if (!parse_rfc6901_array_index(leaf, idx) || idx >= tar->size()) {
            throw_key_error("Invalid or out-of-range array index in key [ " + key + " ].");
        }
        tar->erase(idx);
    } else {
        throw_key_error("Key [ " + key + " ] not found.");
    }
}

nlohmann::json BAASConfig::flatten_json(const nlohmann::json& value)
{
    if (!value.is_object() || value.empty()) {
        return nlohmann::json::object();
    }
    return value.flatten();
}

nlohmann::json BAASConfig::unflatten_json(const nlohmann::json& flat)
{
    if (!flat.is_object() || flat.empty()) {
        return nlohmann::json::object();
    }
    if (flat.size() == 1 && flat.contains("") && flat.at("").is_null()) {
        return nlohmann::json::object();
    }
    return flat.unflatten();
}

void BAASConfig::_check_p(const std::filesystem::path& rel_path)
{
    if (rel_path.filename().extension() != ".json") {
        throw ValueError("Config file must be a json file : [ " + BAASTextUtil::path_to_utf8(rel_path) + " ]");
    }
    this->path = BAAS_CONFIG_DIR.empty() ? rel_path : (BAAS_CONFIG_DIR / rel_path);
    if (!std::filesystem::exists(this->path)) {
        BAAS_LOG_WARN(kLog, "config.not_exist", "path", this->path);
        throw PathError("Config file not exist : [ " + BAASTextUtil::path_to_utf8(this->path) + " ]");
    }
}

void BAASConfig::_init_config()
{
    try {
        std::ifstream file(this->path);
        config = nlohmann::json::parse(file);
        BAAS_LOG_DEBUG(kLog, "config.loaded", "path", this->path);
    } catch (const nlohmann::json::parse_error& e) {
        BAAS_LOG_ERROR(kLog, "config.parse_error", "path", path, "error", e.what());
        throw ValueError(
                "Config Parse Error in [ " + BAASTextUtil::path_to_utf8(path) + " ] : " + std::string(e.what())
        );
    }
}

const BAASConfig* config_name_change = nullptr;

BAAS_NAMESPACE_END
