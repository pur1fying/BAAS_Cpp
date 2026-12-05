#include "config/BAASStaticConfig.h"

BAAS_NAMESPACE_BEGIN

const BAASStaticConfig* static_config = nullptr;

BAASStaticConfig* BAASStaticConfig::staticConfig = nullptr;

const BAASStaticConfig* BAASStaticConfig::getStaticConfig()
{
    if (staticConfig == nullptr) {
        staticConfig = new BAASStaticConfig();
    }
    return staticConfig;
}

BAASStaticConfig::BAASStaticConfig()
    : BAASConfig(CONFIG_TYPE_STATIC_CONFIG)
{
}

BAAS_NAMESPACE_END
