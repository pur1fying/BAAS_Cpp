#pragma once

#include <string>

class BAASStringUtil {
public:
    static std::string format_battle_time_ms(int value) { return std::to_string(value); }
};
