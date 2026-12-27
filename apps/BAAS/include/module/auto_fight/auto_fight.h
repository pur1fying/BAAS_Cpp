#ifndef BAAS_CPP_MODULE_AUTO_FIGHT_AUTO_FIGHT_H_
#define BAAS_CPP_MODULE_AUTO_FIGHT_AUTO_FIGHT_H_

#define BEGIN_AUTO_FIGHT_DATA_UPDATE
#define END_AUTO_FIGHT_DATA_UPDATE

#define BEGIN_AUTO_FIGHT_CONDITIONS
#define END_AUTO_FIGHT_CONDITIONS

#define BEGIN_AUTO_FIGHT_STATES
#define END_AUTO_FIGHT_STATES

#define BEGIN_AUTO_FIGHT_ACTIONS
#define END_AUTO_FIGHT_ACTIONS

#include <cassert>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <opencv2/core/mat.hpp>

#include "module/auto_fight/BattleSessionContext.h"
#include "module/auto_fight/BattleUpdaterScheduler.h"
#include "module/auto_fight/RuntimeEventSink.h"
#include "module/auto_fight/WorkflowRoute.h"
#include "module/auto_fight/actions/auto_fight_act.h"
#include "module/auto_fight/auto_fight_d.h"
#include "module/auto_fight/conditions/BaseCondition.h"
#include "module/auto_fight/screenshot_data/BaseDataUpdater.h"
#include "module/auto_fight/workflow/ConditionConfig.h"
#include "module/auto_fight/workflow/WorkflowModel.h"

BAAS_NAMESPACE_BEGIN

class BAAS;
class CostUpdater;

class AutoFight {
public:
    struct HeadlessHooks {
        std::function<void()> ensure_running;
        std::function<bool(cv::Mat& out_screenshot)> next_fight_frame;
    };

    explicit AutoFight(BAAS* baas);

    explicit AutoFight(std::unique_ptr<BattleSessionContext> session);

    AutoFight(
            std::unique_ptr<BattleSessionContext> session,
            std::unique_ptr<BattleActionContext> action_context
    );

    AutoFight(
            std::unique_ptr<BattleActionContext> action_context,
            HeadlessHooks hooks,
            int max_threads = 2
    );

    ~AutoFight();

    AutoFight(const AutoFight&) = delete;
    AutoFight& operator=(const AutoFight&) = delete;

    void init_workflow(const std::filesystem::path& p = "");

    void init_workflow_file(const std::filesystem::path& explicit_path);

    void init_workflow_from_model(
            const WorkflowModel& workflow,
            std::vector<std::unique_ptr<BaseDataUpdater>> custom_updaters
    );

    using CancelReasonProvider = std::function<std::optional<std::string>()>;

    void set_event_sink(std::shared_ptr<RuntimeEventSink> sink) noexcept;

    void set_cancel_reason_provider(CancelReasonProvider provider) noexcept;

    [[nodiscard]] BattleSnapshot& snapshot() noexcept
    {
        return snapshot_;
    }

    [[nodiscard]] const BattleSnapshot& snapshot() const noexcept
    {
        return snapshot_;
    }

    [[nodiscard]] const BattleCatalog& catalog() const noexcept
    {
        return catalog_;
    }

    [[nodiscard]] std::uint64_t current_state_index() const noexcept
    {
        return _curr_state_idx;
    }

    [[nodiscard]] const std::string& current_state_name() const noexcept
    {
        return all_states[_curr_state_idx].name;
    }

private:
    void _ensure_running();

    void _resolve_workflow_path(const std::filesystem::path& name);

    void _load_and_apply_workflow();

    void _init_skills(const FormationConfig& formation, bool load_templates);

    void _init_single_skill_template(const std::string& skill_name);

    void _bind_workflow_graph(const WorkflowModel& workflow);

    std::shared_ptr<UpdaterRoundRequest> _build_round_request(
            const UpdaterScheduleFlags& flags,
            const ScreenshotFrame& frame
    );

    std::vector<std::uint8_t> _collect_sorted_updater_indices(const UpdaterScheduleFlags& flags) const;

    std::unique_ptr<BattleSessionContext> session_;
    std::filesystem::path workflow_path;
    std::string workflow_name;

BEGIN_AUTO_FIGHT_DATA_UPDATE
public:
    void update_data();

    void display_screenshot_extracted_data();

    inline void set_data_updater_mask(std::uint64_t mask)
    {
        round_flags_.updater_mask = mask;
    }

    inline void reset_data()
    {
        snapshot_.reset_all();
    }

    void update_screenshot();

    inline void set_boss_health_update_flag(std::uint8_t flag)
    {
        round_flags_.boss_health_flags = flag;
    }

    inline void set_skill_cost_update_flag(std::uint32_t flag)
    {
        round_flags_.skill_cost_mask = flag;
    }

private:
    void _init_data_updaters(const WorkflowModel& workflow);

    int d_update_max_thread = 1;
    std::map<std::string, std::uint64_t> d_updater_map;
    BattleCatalog catalog_;
    BattleSnapshot snapshot_;
    UpdaterScheduleFlags round_flags_;
    std::uint64_t round_cnt_ = 0;
    std::shared_ptr<IOcrBackend> ocr_backend_;
    std::vector<std::unique_ptr<BaseDataUpdater>> updaters_;
    CostUpdater* cost_updater_ = nullptr;
END_AUTO_FIGHT_DATA_UPDATE

BEGIN_AUTO_FIGHT_CONDITIONS
public:
    void display_all_cond_info() const noexcept;

    void display_cond_idx_name_map() const noexcept;

private:
    void _init_all_cond(const std::map<std::string, std::optional<ConditionConfig>>& conditions);

    std::vector<std::unique_ptr<BaseCondition>> all_cond;
    std::vector<std::optional<bool>> _cond_is_matched_recorder;
    std::vector<std::optional<bool>> _cond_self_matched;
    std::vector<bool> _cond_checked;
    std::map<std::string, std::uint64_t> _cond_name_idx_map;
END_AUTO_FIGHT_CONDITIONS

BEGIN_AUTO_FIGHT_STATES
public:
    void enter_fight();

    void restart_fight(bool update_room_left_time = false);

    void ensure_fighting_page();

    void start_state_transition(bool skip_enter_fight = false);

    void run_state_transition_loop();

    void display_all_state() const noexcept;

    void display_state_idx_name_map() const noexcept;

private:
    bool _state_start_trans_cond_j_loop();

    bool _try_default_trans();

    void _state_reset_all_cond();

    void _wait_d_update_running_thread_end();

    void _state_update_cond_j_loop_start_t();

    void _start_state_transition_loop();

    void _execute_state_transition();

    inline bool _cond_is_pending(std::uint64_t cond_idx) const
    {
        return !_cond_is_matched_recorder[cond_idx].has_value();
    }

    inline bool _cond_is_satisfied(std::uint64_t cond_idx) const
    {
        assert(_cond_is_matched_recorder[cond_idx].has_value());
        return _cond_is_matched_recorder[cond_idx].value();
    }

    inline bool _cond_is_dissatisfied(std::uint64_t cond_idx) const
    {
        assert(_cond_is_matched_recorder[cond_idx].has_value());
        return !_cond_is_matched_recorder[cond_idx].value();
    }

    bool _state_cond_timeout_update();

    bool _recursive_check_cond_timeout(std::uint64_t cond_idx);

    void _state_cond_j();

    std::optional<bool> _recursive_cond_j(std::uint64_t cond_idx);

    void _state_set_d_update_flags();

    void _recursive_set_d_update_flags(std::uint64_t cond_idx);

    void _init_all_state(const WorkflowModel& workflow);

    std::vector<state_info> all_states;
    std::map<std::string, std::uint64_t> _state_name_idx_map;
    std::uint64_t _curr_state_idx = 0;
    long long _state_cond_j_start_t = 0;
    long long _state_cond_j_loop_start_t = 0;
    long long _state_cond_j_elapsed_t = 0;
    std::optional<std::uint64_t> _state_trans_next_state_idx;
    std::optional<std::size_t> _state_trans_cond_list_idx;
    bool _state_flg_all_trans_cond_dissatisfied = false;
    bool _state_cond_j_loop_running_flg = false;
    std::string start_state_name;
    std::shared_ptr<RuntimeEventSink> event_sink_;
    CancelReasonProvider cancel_reason_provider_;
END_AUTO_FIGHT_STATES

BEGIN_AUTO_FIGHT_ACTIONS
private:
    void _init_actions(const std::map<std::string, std::optional<ActionConfig>>& actions);

    std::unique_ptr<BattleActionContext> action_context_;
    std::unique_ptr<auto_fight_act> _actions;
    std::unique_ptr<BattleUpdaterScheduler> scheduler_;
END_AUTO_FIGHT_ACTIONS
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_MODULE_AUTO_FIGHT_AUTO_FIGHT_H_
