#ifndef BAAS_CPP_MODULE_AUTO_FIGHT_CONDITIONS_SKILLNAMECONDITION_H_
#define BAAS_CPP_MODULE_AUTO_FIGHT_CONDITIONS_SKILLNAMECONDITION_H_

#include <cstdint>
#include <optional>
#include <string>

#include "module/auto_fight/conditions/BaseCondition.h"
#include "module/auto_fight/workflow/ConditionConfig.h"

BAAS_NAMESPACE_BEGIN

class SkillNameCondition : public BaseCondition {
public:
    using Op = SkillNameConditionOp;
    static constexpr auto APPEAR = Op::APPEAR;
    static constexpr auto AT = Op::AT;
    static constexpr auto APPEAR_READY = Op::APPEAR_READY;
    static constexpr auto AT_READY = Op::AT_READY;

    SkillNameCondition(
            const ConditionConfig& config,
            const SkillIndexMap& skill_indices,
            const ConditionIndex& indices = {}
    );

    void reset_state() override;

    void display(const ConditionLogCallback& log) const noexcept override;

    void set_d_update_flag(UpdaterScheduleFlags& flags) const override;

    std::optional<bool> try_match(const BattleSnapshot& snapshot) override;

private:
    Op _op;
    std::string _skill_name;
    std::uint64_t _skill_idx = 0;
    std::uint64_t _p = 0;
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_MODULE_AUTO_FIGHT_CONDITIONS_SKILLNAMECONDITION_H_
