#ifndef BAAS_CPP_CONFIG_GAMESERVER_H_
#define BAAS_CPP_CONFIG_GAMESERVER_H_

#include <string>
#include <vector>

#include "core_defines.h"

BAAS_NAMESPACE_BEGIN

class GameServer {
public:
    static void init();

    static void reset() noexcept;

    [[nodiscard]] static std::string package2server(const std::string& package);

    [[nodiscard]] static std::vector<std::string> valid_servers();
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_CONFIG_GAMESERVER_H_
