#pragma once
#include "module/auto_fight/conditions/CostCondition.h"
namespace baas {
class BossHealthCondition : public BaseCondition {
public:
    enum Op { C_OVER, C_BELOW, C_IN_RANGE, C_INCREASE, C_DECREASE, M_EQUAL };
    static const std::map<std::string, Op> op_map;
    static const std::vector<std::string> op_st_list;
};
}
