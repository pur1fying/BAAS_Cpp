#include "config/BAASGlobalSetting.h"

#include <fstream>
#include <string>
#include <vector>

#include "BAASGlobals.h"

BAAS_NAMESPACE_BEGIN

BAASGlobalSetting* global_setting = nullptr;

std::unique_ptr<BAASGlobalSetting> BAASGlobalSetting::globalSetting;

BAASGlobalSetting* BAASGlobalSetting::getGlobalSetting()
{
    if (globalSetting == nullptr) {
        globalSetting = std::make_unique<BAASGlobalSetting>(Key{});
    }
    return globalSetting.get();
}

void BAASGlobalSetting::reset() noexcept
{
    global_setting = nullptr;
    globalSetting.reset();
}

BAASGlobalSetting::BAASGlobalSetting(Key)
    : BAASConfig(
              BAAS_CONFIG_DIR / "global_setting.json",
              BAASGlobalLogger
      )
{
    update_global_setting();
    save();
}

void BAASGlobalSetting::check_global_setting_exist()
{
    if (default_global_setting == nullptr) {
        throw RuntimeError("default_global_setting is not initialized.");
    }
    std::filesystem::path global_setting_path = BAAS_CONFIG_DIR / "global_setting.json";
    if (!std::filesystem::exists(global_setting_path)) {
        if (BAASGlobalLogger != nullptr) {
            BAASGlobalLogger->sub_title("Write Default Global Setting");
        }
        if (global_setting_path.has_parent_path()) {
            std::filesystem::create_directories(global_setting_path.parent_path());
        }
        std::ofstream ofs(global_setting_path);
        ofs << default_global_setting->get_config().dump(4);
        ofs.close();
    }
    if (!std::filesystem::exists(global_setting_path)) {
        if (BAASGlobalLogger != nullptr) {
            BAASGlobalLogger->BAASError("Failed to write default global setting.");
        }
        throw PathError("Global Setting Do Not Exist");
    }
}

void BAASGlobalSetting::update_global_setting()
{
    if (default_global_setting == nullptr) {
        throw RuntimeError("default_global_setting is not initialized.");
    }
    update_global_setting(*default_global_setting);
}

void BAASGlobalSetting::update_global_setting(const BAASConfig& reference_setting)
{
    if (logger != nullptr) {
        logger->BAASInfo("Global config update");
    }
    nlohmann::json flat_current = flatten_json(config);
    const nlohmann::json flat_default = flatten_json(reference_setting.get_config());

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

BAAS_NAMESPACE_END
