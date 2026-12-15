#include "config/BAASStaticConfig.h"

BAAS_NAMESPACE_BEGIN

const BAASStaticConfig* static_config = nullptr;

std::unique_ptr<BAASStaticConfig> BAASStaticConfig::staticConfig;

const BAASStaticConfig* BAASStaticConfig::getStaticConfig()
{
    if (staticConfig == nullptr) {
        staticConfig = std::make_unique<BAASStaticConfig>(Key{});
    }
    return staticConfig.get();
}

void BAASStaticConfig::reset() noexcept
{
    static_config = nullptr;
    staticConfig.reset();
}

BAASStaticConfig::BAASStaticConfig(Key)
    : BAASConfig(CONFIG_TYPE_STATIC_CONFIG)
{
}

BAAS_NAMESPACE_END
