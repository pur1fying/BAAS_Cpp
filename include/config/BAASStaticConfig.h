#ifndef BAAS_CPP_CONFIG_BAASSTATICCONFIG_H_
#define BAAS_CPP_CONFIG_BAASSTATICCONFIG_H_

#include <memory>
#include <string>
#include <vector>

#include "config/BAASConfig.h"

BAAS_NAMESPACE_BEGIN

class BAASStaticConfig : public BAASConfig {
    struct Key {};

public:
    explicit BAASStaticConfig(Key);

    BAASStaticConfig(const BAASStaticConfig&) = delete;
    BAASStaticConfig& operator=(const BAASStaticConfig&) = delete;

    static void reset() noexcept;

    [[nodiscard]] static std::shared_ptr<const BAASStaticConfig> get_shared();

    [[nodiscard]] static std::shared_ptr<const BAASStaticConfig> current_shared() noexcept;

    [[nodiscard]] static const BAASStaticConfig* getStaticConfig();

    [[nodiscard]] inline std::vector<std::string> adb_binary_dirs() const noexcept
    {
        return get("adb_binary_dirs", std::vector<std::string>{});
    }

    [[nodiscard]] inline std::vector<std::string> valid_packages() const noexcept
    {
        return get("valid_packages", std::vector<std::string>{});
    }

private:
    static std::shared_ptr<const BAASStaticConfig> staticConfig;
};

extern const BAASStaticConfig* static_config;

BAAS_NAMESPACE_END

#endif // BAAS_CPP_CONFIG_BAASSTATICCONFIG_H_
