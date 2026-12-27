#include "config/GameServer.h"

#include <map>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <utility>
#include <vector>

#include "BAASExceptions.h"
#include "config/BAASStaticConfig.h"

BAAS_NAMESPACE_BEGIN

namespace {

std::shared_mutex game_server_mutex;
std::vector<std::string> cached_valid_servers;
std::map<std::string, std::string> cached_package_to_server;

} // namespace

void GameServer::init()
{
    const auto cfg = BAASStaticConfig::current_shared();
    if (!cfg) {
        throw RuntimeError("static_config is not initialized.");
    }

    auto servers = cfg->get("servers", std::vector<std::string>{});
    if (servers.empty()) {
        throw ValueError("Static config contains no servers.");
    }

    auto package_map = cfg->get("package2server", std::map<std::string, std::string>{});
    if (package_map.empty()) {
        throw ValueError("Static config contains no package2server mapping.");
    }

    std::unique_lock<std::shared_mutex> lock(game_server_mutex);
    cached_valid_servers = std::move(servers);
    cached_package_to_server = std::move(package_map);
}

void GameServer::reset() noexcept
{
    std::unique_lock<std::shared_mutex> lock(game_server_mutex);
    cached_valid_servers.clear();
    cached_package_to_server.clear();
}

std::string GameServer::package2server(const std::string& package)
{
    std::shared_lock<std::shared_mutex> lock(game_server_mutex);
    const auto it = cached_package_to_server.find(package);
    if (it != cached_package_to_server.end()) {
        return it->second;
    }
    return "CN";
}

std::vector<std::string> GameServer::valid_servers()
{
    std::shared_lock<std::shared_mutex> lock(game_server_mutex);
    return cached_valid_servers;
}

BAAS_NAMESPACE_END
