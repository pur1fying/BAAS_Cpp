#include "config/BAASStaticConfig.h"

#include <mutex>

BAAS_NAMESPACE_BEGIN

namespace {

std::mutex static_config_mutex;

} // namespace

const BAASStaticConfig* static_config = nullptr;

std::unique_ptr<BAASStaticConfig> BAASStaticConfig::staticConfig;

const BAASStaticConfig* BAASStaticConfig::getStaticConfig()
{
    std::lock_guard<std::mutex> lock(static_config_mutex);
    if (staticConfig == nullptr) {
        staticConfig = std::make_unique<BAASStaticConfig>(Key{});
    }
    return staticConfig.get();
}

void BAASStaticConfig::reset() noexcept
{
    std::lock_guard<std::mutex> lock(static_config_mutex);
    static_config = nullptr;
    staticConfig.reset();
}

BAASStaticConfig::BAASStaticConfig(Key)
    : BAASConfig(CONFIG_TYPE_STATIC_CONFIG)
{
}

BAAS_NAMESPACE_END
