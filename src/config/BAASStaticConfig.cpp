#include "config/BAASStaticConfig.h"

#include <mutex>
#include <utility>

BAAS_NAMESPACE_BEGIN

namespace {

std::mutex static_config_mutex;

} // namespace

const BAASStaticConfig* static_config = nullptr;

std::shared_ptr<const BAASStaticConfig> BAASStaticConfig::staticConfig;

std::shared_ptr<const BAASStaticConfig> BAASStaticConfig::get_shared()
{
    std::lock_guard<std::mutex> lock(static_config_mutex);
    if (!staticConfig) {
        staticConfig = std::make_shared<BAASStaticConfig>(Key{});
        static_config = staticConfig.get();
    }
    return staticConfig;
}

std::shared_ptr<const BAASStaticConfig> BAASStaticConfig::current_shared() noexcept
{
    std::lock_guard<std::mutex> lock(static_config_mutex);
    return staticConfig;
}

const BAASStaticConfig* BAASStaticConfig::getStaticConfig()
{
    return get_shared().get();
}

void BAASStaticConfig::reset() noexcept
{
    std::shared_ptr<const BAASStaticConfig> old_config;
    {
        std::lock_guard<std::mutex> lock(static_config_mutex);
        static_config = nullptr;
        old_config = std::move(staticConfig);
    }
}

BAASStaticConfig::BAASStaticConfig(Key)
    : BAASConfig(CONFIG_TYPE_STATIC_CONFIG)
{
}

BAAS_NAMESPACE_END
