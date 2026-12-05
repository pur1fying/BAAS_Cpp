#ifndef BAAS_CPP_CONFIG_BAASUSERCONFIG_H_
#define BAAS_CPP_CONFIG_BAASUSERCONFIG_H_

#include <filesystem>
#include <string>

#include "config/BAASConfig.h"

BAAS_NAMESPACE_BEGIN

class BAASUserConfig : public BAASConfig {
public:
    explicit BAASUserConfig(
            const nlohmann::json& j,
            BAASLogger* logger = BAASGlobalLogger
    )
        : BAASConfig(j, logger)
    {
    }

    explicit BAASUserConfig(
            const std::filesystem::path& path,
            BAASLogger* logger,
            bool create = false
    )
        : BAASConfig(path, logger, create)
    {
    }

    explicit BAASUserConfig(int config_type)
        : BAASConfig(config_type)
    {
    }

    explicit BAASUserConfig(const std::string& path)
        : BAASConfig(path)
    {
    }

    explicit BAASUserConfig(const std::filesystem::path& path)
        : BAASConfig(path)
    {
    }

    void config_update();

    void config_update(const BAASConfig& reference_template);

    void update_name();

    void update_name(const BAASConfig& name_mapping);

    [[nodiscard]] inline std::string serial() const
    {
        return getString("/emulator/serial");
    }

    [[nodiscard]] inline std::string screenshot_method() const
    {
        return getString("/emulator/screenshot_method");
    }

    [[nodiscard]] inline std::string control_method() const
    {
        return getString("/emulator/control_method");
    }

    [[nodiscard]] inline double screenshot_interval() const
    {
        return getDouble("/script/screenshot_interval");
    }

    [[nodiscard]] inline bool script_show_image_compare_log() const
    {
        return getBool("/script/show_image_compare_log");
    }
};

extern const BAASUserConfig* config_template;

BAAS_NAMESPACE_END

#endif // BAAS_CPP_CONFIG_BAASUSERCONFIG_H_
