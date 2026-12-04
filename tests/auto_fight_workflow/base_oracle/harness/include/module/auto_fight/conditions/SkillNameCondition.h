#pragma once
#include "module/auto_fight/conditions/CostCondition.h"
namespace baas {
class SkillNameCondition : public BaseCondition {
public:
    enum Op { APPEAR, AT, APPEAR_READY, AT_READY };
    static const std::map<std::string, Op> op_map;
    static const std::vector<std::string> op_st_list;
};
}
