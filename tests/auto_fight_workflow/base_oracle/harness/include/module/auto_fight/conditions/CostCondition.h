#pragma once
#include <map>
#include <string>
#include <vector>
namespace baas {
class BAAS;
struct auto_fight_d;
class BaseCondition {
public:
    enum ConditionType { A_COMBINED, O_COMBINED, COST, SKILL_NAME, SKILL_COST, ACC_PHASE, AUTO_STATE, BOSS_HEALTH, BATTLE_TIME };
    static const std::map<std::string, ConditionType> cond_type_map;
    static const std::vector<std::string> cond_type_st_list;
    virtual ~BaseCondition() = default;
    virtual void reset_state() {}
    virtual bool try_match() { return false; }
    [[nodiscard]] virtual long long get_timeout() const { return 0; }
};
class CostCondition : public BaseCondition {
public:
    enum class Op { DECREASE };
    CostCondition(BAAS*, auto_fight_d*, Op, double, long long timeout) : timeout_(timeout) {}
    void reset_state() override {}
    bool try_match() override { return false; }
    [[nodiscard]] long long get_timeout() const override { return timeout_; }
private:
    long long timeout_;
};
}
