#include "config/BAASUserConfig.h"

#include <cassert>
#include <string>
#include <vector>

BAAS_NAMESPACE_BEGIN

const BAASUserConfig* config_template = nullptr;

void BAASUserConfig::config_update()
{
    if (config_template == nullptr) {
        throw RuntimeError("config_template is not initialized.");
    }
    config_update(*config_template);
}

void BAASUserConfig::config_update(const BAASConfig& reference_template)
{
    if (logger != nullptr) {
        logger->sub_title("User Config Key Update.");
    }
    nlohmann::json flat_current = flatten_json(config);
    const nlohmann::json flat_default = flatten_json(reference_template.get_config());

    std::vector<std::string> keys_to_remove;
    for (const auto& item : flat_current.items()) {
        if (!flat_default.contains(item.key())) {
            if (logger != nullptr) {
                logger->BAASInfo("Remove [ " + item.key() + " ]");
            }
            keys_to_remove.push_back(item.key());
        }
    }
    for (const auto& key : keys_to_remove) {
        flat_current.erase(key);
    }

    for (const auto& item : flat_default.items()) {
        if (!flat_current.contains(item.key())) {
            if (logger != nullptr) {
                logger->BAASInfo("Add [ " + item.key() + " ]");
            }
            flat_current[item.key()] = item.value();
        }
    }

    config = unflatten_json(flat_current);
}

void BAASUserConfig::update_name()
{
    if (config_name_change == nullptr) {
        throw RuntimeError("config_name_change is not initialized.");
    }
    update_name(*config_name_change);
}

void BAASUserConfig::update_name(const BAASConfig& name_mapping)
{
    if (logger != nullptr) {
        logger->BAASInfo("User Config Name Update");
    }
    nlohmann::json flat_current = flatten_json(config);
    for (const auto& item : name_mapping.get_config().items()) {
        assert(item.value().is_string());
        const std::string target_key = item.value().get<std::string>();
        if (flat_current.contains(item.key())) {
            flat_current[target_key] = flat_current[item.key()];
            flat_current.erase(item.key());
        } else if (!flat_current.contains(target_key) && logger != nullptr) {
            logger->BAASWarn(
                    "Didn't find either new( " + target_key + " ) or old( " + item.key() + " ) key in config :"
            );
            logger->Path(path, 3);
        }
    }
    config = unflatten_json(flat_current);
}

BAAS_NAMESPACE_END
