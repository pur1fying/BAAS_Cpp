#include "config/BAASConfig.h"

#include <fstream>
#include <iostream>
#include <vector>

#include "BAASGlobals.h"

BAAS_NAMESPACE_BEGIN

BAASConfig::BAASConfig(
        const nlohmann::json& j,
        BAASLogger* in_logger
)
    : logger(in_logger != nullptr ? in_logger : BAASGlobalLogger),
      config(j)
{
}

BAASConfig::BAASConfig(
        const std::filesystem::path& file_path,
        BAASLogger* in_logger,
        bool create
)
    : logger(in_logger != nullptr ? in_logger : BAASGlobalLogger),
      path(file_path)
{
    if (std::filesystem::exists(path)) {
        try {
            std::ifstream file(path);
            config = nlohmann::json::parse(file);
            if (BAASGlobalLogger != nullptr) {
                BAASGlobalLogger->sub_title("Config Load");
                BAASGlobalLogger->Path(path);
            }
        } catch (const nlohmann::json::parse_error& e) {
            if (logger != nullptr) {
                logger->BAASError("Config");
                logger->Path(path, 3);
                logger->BAASError("parse error : " + std::string(e.what()));
            }
            throw ValueError(
                    "Config parse error in [ " + path.string() + " ] : " + std::string(e.what())
            );
        }
    } else {
        if (logger != nullptr) {
            logger->sub_title("Config Not Exist");
            logger->Path(path);
        }
        if (create) {
            if (logger != nullptr) {
                logger->BAASInfo("Creating new config file.");
            }
            if (path.has_parent_path()) {
                std::filesystem::create_directories(path.parent_path());
            }
            config = nlohmann::json::object();
            std::ofstream ofs(path);
            ofs << "{}";
            return;
        }
        throw PathError("Config file not exist : [ " + path.string() + " ]");
    }
}

BAASConfig::BAASConfig(int type_id)
    : logger(BAASGlobalLogger)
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
        case CONFIG_TYPE_DEFAULT_GLOBAL_SETTING:
            path /= "global_setting.json";
            break;
        default:
            throw ValueError("Invalid config type : [ " + std::to_string(type_id) + " ].");
    }
    if (std::filesystem::exists(path)) {
        try {
            std::ifstream file(path);
            config = nlohmann::json::parse(file);
            if (BAASGlobalLogger != nullptr) {
                BAASGlobalLogger->sub_title("Config Load");
                BAASGlobalLogger->Path(path);
            }
        } catch (const nlohmann::json::parse_error& e) {
            if (BAASGlobalLogger != nullptr) {
                BAASGlobalLogger->BAASError("Config");
                BAASGlobalLogger->Path(path, 4);
                BAASGlobalLogger->BAASError("parse error : " + std::string(e.what()));
            }
            throw ValueError(
                    "Config parse error in [ " + path.string() + " ] : " + std::string(e.what())
            );
        }
    } else {
        if (BAASGlobalLogger != nullptr) {
            BAASGlobalLogger->sub_title("Config Not Exist");
            BAASGlobalLogger->Path(path);
        }
        throw PathError("Config file not exist : [ " + path.string() + " ]");
    }
}

BAASConfig::BAASConfig(const std::filesystem::path& rel_path)
{
    _check_p(rel_path);
    _init_config();
}

BAASConfig::BAASConfig(const std::string& rel_path)
    : BAASConfig(std::filesystem::path(rel_path))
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
        throw PathError("Failed to open config file for writing : [ " + path.string() + " ]");
    }
    file << config.dump(4);
}

void BAASConfig::remove(const std::string& key)
{
    assert(!key.empty());
    if (key.empty()) {
        throw_key_error("Key cannot be empty.");
    }
    if (key.find('/') == std::string::npos) {
        auto it = findByKey(key);
        config.erase(it);
        return;
    }

    std::vector<std::string> keys;
    BAASStringUtil::stringSplit(key, '/', keys);
    if (keys.empty()) {
        throw_key_error("Key [ " + key + " ] not found.");
    }

    nlohmann::json* tar = &config;
    const int last_idx = static_cast<int>(keys.size()) - 1;
    for (int i = 0; i < last_idx; ++i) {
        if (tar->is_object()) {
            auto it = tar->find(keys[i]);
            if (it == tar->end()) {
                throw_key_error("Key [ " + key + " ] not found.");
            }
            tar = &(*it);
        } else if (tar->is_array()) {
            std::size_t idx = 0;
            std::size_t parsed_chars = 0;
            try {
                int parsed = std::stoi(keys[i], &parsed_chars);
                if (parsed_chars != keys[i].size() || parsed < 0) {
                    throw_key_error("Invalid array index in key [ " + key + " ].");
                }
                idx = static_cast<std::size_t>(parsed);
            } catch (const BAASException&) {
                throw;
            } catch (const std::exception& e) {
                throw_key_error(e.what());
            }
            if (idx >= tar->size()) {
                throw_key_error("Array index out of range in key [ " + key + " ].");
            }
            tar = &((*tar)[idx]);
        } else {
            throw_key_error("Key [ " + key + " ] not found.");
        }
    }

    const std::string& leaf = keys[last_idx];
    if (tar->is_object()) {
        auto it = tar->find(leaf);
        if (it == tar->end()) {
            throw_key_error("Key [ " + key + " ] not found.");
        }
        tar->erase(it);
    } else if (tar->is_array()) {
        std::size_t idx = 0;
        std::size_t parsed_chars = 0;
        try {
            int parsed = std::stoi(leaf, &parsed_chars);
            if (parsed_chars != leaf.size() || parsed < 0) {
                throw_key_error("Invalid array index in key [ " + key + " ].");
            }
            idx = static_cast<std::size_t>(parsed);
        } catch (const BAASException&) {
            throw;
        } catch (const std::exception& e) {
            throw_key_error(e.what());
        }
        if (idx >= tar->size()) {
            throw_key_error("Array index out of range in key [ " + key + " ].");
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

void BAASConfig::my_flatten()
{
    config = flatten_json(config);
}

void BAASConfig::my_unflatten()
{
    config = unflatten_json(config);
}

void BAASConfig::show(
        int indent,
        bool ensure_ascii
) const
{
    std::cout << config.dump(indent, ' ', ensure_ascii) << std::endl;
}

void BAASConfig::diff(
        const nlohmann::json& j,
        nlohmann::json& result
) const
{
    result = nlohmann::json::diff(j, config);
}

void BAASConfig::clear() noexcept
{
    config.clear();
}

void BAASConfig::replace_all(const nlohmann::json& new_config)
{
    config = new_config;
}

void BAASConfig::_get_logger()
{
    logger = BAASLogger::get(config_name);
}

void BAASConfig::_check_p(const std::filesystem::path& rel_path)
{
    config_name = rel_path.parent_path().string();
    _get_logger();
    config_type = rel_path.filename().string();

    if (rel_path.filename().extension() != ".json") {
        throw ValueError("Config file must be a json file : [ " + rel_path.string() + " ]");
    }
    this->path = BAAS_CONFIG_DIR.empty() ? rel_path : (BAAS_CONFIG_DIR / rel_path);
    if (!std::filesystem::exists(this->path)) {
        if (BAASGlobalLogger != nullptr) {
            BAASGlobalLogger->sub_title("Config Not Exist");
            BAASGlobalLogger->Path(this->path);
        }
        throw PathError("Config file not exist : [ " + this->path.string() + " ]");
    }
}

void BAASConfig::_init_config()
{
    try {
        std::ifstream file(this->path);
        config = nlohmann::json::parse(file);
        if (BAASGlobalLogger != nullptr) {
            BAASGlobalLogger->sub_title("Config Load");
            BAASGlobalLogger->Path(this->path);
        }
    } catch (const nlohmann::json::parse_error& e) {
        if (BAASGlobalLogger != nullptr) {
            BAASGlobalLogger->BAASError("Config");
            BAASGlobalLogger->Path(path, 3);
            BAASGlobalLogger->BAASError("parse error : " + std::string(e.what()));
        }
        throw ValueError(
                "Config Parse Error in [ " + path.string() + " ] : " + std::string(e.what())
        );
    }
}

const BAASConfig* config_name_change = nullptr;
std::unique_ptr<const BAASConfig> default_global_setting;

BAAS_NAMESPACE_END
