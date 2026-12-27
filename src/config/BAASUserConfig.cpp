#include "config/BAASUserConfig.h"

#include <string>
#include <vector>

#include "log/BAASModuleLogger.h"

BAAS_NAMESPACE_BEGIN

namespace {

const auto kLog = baas_get_logger("config.user");

} // namespace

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
    BAAS_LOG_INFO(kLog, "config.user.key_update_start");
    nlohmann::json flat_current = flatten_json(config);
    const nlohmann::json flat_default = flatten_json(reference_template.get_config());

    std::vector<std::string> keys_to_remove;
    for (const auto& item : flat_current.items()) {
        if (!flat_default.contains(item.key())) {
            BAAS_LOG_INFO(kLog, "config.user.key_removed", "key", item.key());
            keys_to_remove.push_back(item.key());
        }
    }
    for (const auto& key : keys_to_remove) {
        flat_current.erase(key);
    }

    for (const auto& item : flat_default.items()) {
        if (!flat_current.contains(item.key())) {
            BAAS_LOG_INFO(kLog, "config.user.key_added", "key", item.key());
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
    BAAS_LOG_INFO(kLog, "config.user.name_update_start");
    nlohmann::json flat_current = flatten_json(config);
    for (const auto& item : name_mapping.get_config().items()) {
        if (!item.value().is_string()) {
            throw ValueError("Config rename target must be a string for key [ " + item.key() + " ].");
        }
        const std::string target_key = item.value().get<std::string>();
        if (flat_current.contains(item.key())) {
            flat_current[target_key] = flat_current[item.key()];
            flat_current.erase(item.key());
        } else if (!flat_current.contains(target_key)) {
            BAAS_LOG_WARN(
                    kLog,
                    "config.user.rename_key_missing",
                    "old_key",
                    item.key(),
                    "new_key",
                    target_key,
                    "path",
                    path
            );
        }
    }
    config = unflatten_json(flat_current);
}

BAAS_NAMESPACE_END
