#include "module/auto_fight/auto_fight.h"

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "BAAS.h"
#include "BAASExceptions.h"
#include "BAASGlobals.h"
#include "BAASImageResource.h"
#include "config/BAASStaticConfig.h"
#include "log/BAASModuleLogger.h"
#include "module/auto_fight/WorkflowRoute.h"
#include "module/auto_fight/conditions/ConditionFactory.h"
#include "module/auto_fight/conditions/condition_runtime_evaluator.h"
#include "module/auto_fight/screenshot_data/AccelerationPhaseUpdater.h"
#include "module/auto_fight/screenshot_data/AutoStateUpdater.h"
#include "module/auto_fight/screenshot_data/BattleTimeUpdater.h"
#include "module/auto_fight/screenshot_data/BossHealthUpdater.h"
#include "module/auto_fight/screenshot_data/CostUpdater.h"
#include "module/auto_fight/screenshot_data/ObjectPositionUpdater.h"
#include "module/auto_fight/screenshot_data/SkillCostUpdater.h"
#include "module/auto_fight/screenshot_data/SkillNameUpdater.h"
#include "module/auto_fight/workflow/ConditionConfig.h"
#include "module/auto_fight/workflow/WorkflowFileParser.h"
#include "module/auto_fight/workflow/WorkflowResources.h"
#include "utils.h"
#include "utils/BAASChronoUtil.h"
#include "utils/BAASTextUtil.h"

BAAS_NAMESPACE_BEGIN

namespace {

const auto kLog = baas_get_logger("autofight.core");

bool needs_object_positions(const WorkflowModel& workflow)
{
    if (workflow.formation.front && !workflow.formation.front->empty()) {
        return true;
    }
    for (const auto& entry : workflow.actions) {
        if (!entry.second) {
            continue;
        }
        for (const auto& step : entry.second->steps) {
            if (step && step->type == ActionType::SKILL && step->target_op != SkillTargetOp::FIXED) {
                return true;
            }
        }
    }
    return false;
}

class BaasBattleSessionContext final : public BattleSessionContext {
public:
    explicit BaasBattleSessionContext(BAAS& baas)
        : baas_(baas)
    {
    }

    void ensure_running() override
    {
        if (!baas_.is_running()) {
            throw HumanTakeOverError("Stop signaled");
        }
    }

    [[nodiscard]] int max_updater_threads() const noexcept override
    {
        const BAASUserConfig* cfg = baas_.get_config();
        if (cfg == nullptr) {
            return 4;
        }
        try {
            return (std::max)(1, cfg->getInt("/auto_fight/d_update_max_thread", 4));
        } catch (...) {
            return 4;
        }
    }

    [[nodiscard]] bool has_live_device() const noexcept override
    {
        return true;
    }

    [[nodiscard]] const BAASUserConfig* user_config() const noexcept override
    {
        return baas_.get_config();
    }

    [[nodiscard]] std::string server() const override
    {
        return baas_.get_server();
    }

    [[nodiscard]] std::string language() const override
    {
        return baas_.get_language();
    }

    [[nodiscard]] std::string image_resource_prefix() const override
    {
        return baas_.get_image_resource_prefix();
    }

    [[nodiscard]] std::shared_ptr<IOcrBackend> ocr_backend() override
    {
        return baas_.ocr_backend_shared();
    }

    [[nodiscard]] FeatureContext make_feature_context(bool show_log) const override
    {
        return baas_.make_feature_context(show_log);
    }

    void capture_screenshot_and_reset_features() override
    {
        baas_.i_update_screenshot_array();
        baas_.reset_all_feature();
    }

    [[nodiscard]] ScreenshotFrame latest_frame() const override
    {
        return baas_.latest_frame();
    }

    [[nodiscard]] bool at_fight_page() override
    {
        FeatureMatchResult result;
        return baas_.feature_appear("fight_pause-button_appear", result, false);
    }

    bool next_fight_frame(ScreenshotFrame& out_frame) override
    {
        baas_.i_update_screenshot_array();
        baas_.reset_all_feature();
        if (!at_fight_page()) {
            return false;
        }
        out_frame = baas_.latest_frame();
        return true;
    }

    void solve_procedure(
            const std::string& name,
            bool skip_first_screenshot
    ) override
    {
        ensure_running();
        baas_.solve_procedure(name, skip_first_screenshot);
    }

    void solve_procedure(
            const std::string& name,
            ProcedureResult& out,
            bool skip_first_screenshot
    ) override
    {
        ensure_running();
        baas_.solve_procedure(name, out, skip_first_screenshot);
    }

    void solve_procedure(
            const std::string& name,
            const ProcedurePatch& patch,
            bool skip_first_screenshot
    ) override
    {
        ensure_running();
        baas_.solve_procedure(name, patch, skip_first_screenshot);
    }

private:
    BAAS& baas_;
};

std::unique_ptr<BattleSessionContext> make_baas_session_context(BAAS* baas)
{
    if (baas == nullptr) {
        throw ValueError("AutoFight received null BAAS pointer.");
    }
    return std::make_unique<BaasBattleSessionContext>(*baas);
}

class HeadlessBattleSessionContext final : public BattleSessionContext {
public:
    HeadlessBattleSessionContext(
            AutoFight::HeadlessHooks hooks,
            int max_threads
    )
        : hooks_(std::move(hooks)),
          max_threads_((std::max)(1, max_threads))
    {
    }

    void ensure_running() override
    {
        if (hooks_.ensure_running) {
            hooks_.ensure_running();
        }
    }

    [[nodiscard]] int max_updater_threads() const noexcept override
    {
        return max_threads_;
    }

    bool next_fight_frame(ScreenshotFrame& out_frame) override
    {
        if (!hooks_.next_fight_frame) {
            out_frame = {};
            return true;
        }
        cv::Mat headless_mat;
        if (!hooks_.next_fight_frame(headless_mat)) {
            return false;
        }
        out_frame = ScreenshotFrame::from_unique_mat(std::move(headless_mat));
        return true;
    }

private:
    AutoFight::HeadlessHooks hooks_;
    int max_threads_;
};

class SessionBattleActionContext final : public BattleActionContext {
public:
    SessionBattleActionContext(
            BattleSessionContext& session,
            const BattleCatalog& catalog,
            BattleSnapshot& snapshot,
            CostUpdater*& cost_updater
    )
        : session_(session),
          catalog_(catalog),
          snapshot_(snapshot),
          cost_updater_(cost_updater)
    {
    }

    [[nodiscard]] const NameIndexMap& skill_name_indices() const noexcept override
    {
        return catalog_.skill_name_to_index_map;
    }

    [[nodiscard]] const NameIndexMap& object_name_indices() const noexcept override
    {
        return catalog_.obj_name_to_index_map;
    }

    [[nodiscard]] BattleSnapshot& snapshot() noexcept override
    {
        return snapshot_;
    }

    [[nodiscard]] const BattleSnapshot& snapshot() const noexcept override
    {
        return snapshot_;
    }

    void ensure_running() override
    {
        session_.ensure_running();
    }

    void solve_procedure(const std::string& name, bool skip_first_screenshot) override
    {
        session_.ensure_running();
        session_.solve_procedure(name, skip_first_screenshot);
    }

    void solve_procedure(
            const std::string& name,
            ProcedureResult& out,
            bool skip_first_screenshot
    ) override
    {
        session_.ensure_running();
        session_.solve_procedure(name, out, skip_first_screenshot);
    }

    void solve_procedure(
            const std::string& name,
            const ProcedurePatch& patch,
            bool skip_first_screenshot
    ) override
    {
        session_.ensure_running();
        session_.solve_procedure(name, patch, skip_first_screenshot);
    }

    void update_cost_synchronously() override
    {
        session_.ensure_running();
        session_.capture_screenshot_and_reset_features();
        if (cost_updater_ == nullptr) {
            return;
        }
        const ScreenshotFrame frame = session_.latest_frame();
        const FeatureContext feature_ctx = session_.make_feature_context(false);
        snapshot_.cost = cost_updater_->recognize_cost(frame.canonical_1280(), feature_ctx);
    }

private:
    BattleSessionContext& session_;
    const BattleCatalog& catalog_;
    BattleSnapshot& snapshot_;
    CostUpdater*& cost_updater_;
};

struct StateExitDrainGuard {
    BattleUpdaterScheduler* scheduler = nullptr;

    ~StateExitDrainGuard() noexcept
    {
        if (scheduler != nullptr) {
            try {
                scheduler->drain_in_flight();
            } catch (...) {
            }
        }
    }
};

} // namespace

AutoFight::AutoFight(BAAS* baas)
    : AutoFight(make_baas_session_context(baas), nullptr)
{
}

AutoFight::AutoFight(std::unique_ptr<BattleSessionContext> session)
    : AutoFight(std::move(session), nullptr)
{
}

AutoFight::AutoFight(
        std::unique_ptr<BattleSessionContext> session,
        std::unique_ptr<BattleActionContext> action_context
)
    : session_(std::move(session)),
      d_update_max_thread(session_ ? (std::max)(1, session_->max_updater_threads()) : 1),
      action_context_(std::move(action_context))
{
    if (!session_) {
        throw ValueError("AutoFight received null BattleSessionContext.");
    }
    if (!action_context_) {
        action_context_ = std::make_unique<SessionBattleActionContext>(
                *session_,
                catalog_,
                snapshot_,
                cost_updater_
        );
    }
    scheduler_ = std::make_unique<BattleUpdaterScheduler>(d_update_max_thread);
}

AutoFight::AutoFight(
        std::unique_ptr<BattleActionContext> action_context,
        HeadlessHooks hooks,
        int max_threads
)
    : AutoFight(
              std::make_unique<HeadlessBattleSessionContext>(std::move(hooks), max_threads),
              std::move(action_context)
      )
{
}

AutoFight::~AutoFight()
{
    BAAS_LOG_INFO(kLog, "autofight.exited");
    _wait_d_update_running_thread_end();
    if (scheduler_) {
        scheduler_->shutdown();
    }
    cost_updater_ = nullptr;
    updaters_.clear();
    ocr_backend_.reset();
    _actions.reset();
    action_context_.reset();
    session_.reset();
}

void AutoFight::_ensure_running()
{
    if (cancel_reason_provider_) {
        if (const auto reason = cancel_reason_provider_(); reason.has_value()) {
            throw BAASRunCancelledError(reason->empty() ? std::string("Run cancelled") : *reason);
        }
    }
    session_->ensure_running();
}

void AutoFight::_init_data_updaters(const WorkflowModel& workflow)
{
    _wait_d_update_running_thread_end();
    updaters_.clear();
    cost_updater_ = nullptr;
    d_updater_map.clear();
    catalog_.all_possible_obj_names = *workflow.formation.front;

    const FeatureContext cost_ctx = session_->make_feature_context(false);
    const BAASUserConfig* user_cfg = session_->user_config();
    ocr_backend_ = session_->ocr_backend();
    if (!ocr_backend_) {
        throw RuntimeError("BattleSessionContext has no OCR backend.");
    }
    IOcrBackend& ocr = *ocr_backend_;

    // BIT [ 0 ]: cost
    auto cost_updater = std::make_unique<CostUpdater>(user_cfg, catalog_);
    cost_updater_ = cost_updater.get();
    updaters_.push_back(std::move(cost_updater));
    d_updater_map["cost"] = 1ULL << 0;

    // BIT [ 1 ]: boss health
    updaters_.push_back(std::make_unique<BossHealthUpdater>(ocr, *workflow.boss_health));
    d_updater_map["boss_health"] = 1ULL << 1;

    // BIT [ 2 ]: skill name
    updaters_.push_back(std::make_unique<SkillNameUpdater>(catalog_));
    d_updater_map["skill_name"] = 1ULL << 2;

    // BIT [ 3 ]: skill cost
    updaters_.push_back(std::make_unique<SkillCostUpdater>(
            ocr,
            workflow_resources().skill_cost_regions,
            workflow_resources().skill_cost_ocr_model,
            workflow_resources().skill_cost_score_threshold));
    d_updater_map["skill_cost"] = 1ULL << 3;

    // BIT [ 4 ]: acceleration phase
    updaters_.push_back(std::make_unique<AccelerationPhaseUpdater>(cost_ctx));
    d_updater_map["acc_phase"] = 1ULL << 4;

    // BIT [ 5 ]: auto state
    updaters_.push_back(std::make_unique<AutoStateUpdater>(cost_ctx));
    d_updater_map["auto_state"] = 1ULL << 5;

    // BIT [ 6 ]: object position
    if (needs_object_positions(workflow)) {
        updaters_.push_back(std::make_unique<ObjectPositionUpdater>(
                user_cfg, *workflow.yolo, catalog_, snapshot_));
        d_updater_map["object_position"] = 1ULL << 6;
    } else {
        // Preserve the bit-7 battle timer even without the bit-6 detector.
        updaters_.emplace_back();
    }

    // BIT [ 7 ]: battle left time
    updaters_.push_back(std::make_unique<BattleTimeUpdater>(ocr, *workflow.battle_time));
    d_updater_map["battle_time"] = 1ULL << 7;

    const auto initial_mask = updaters_[6] ? UpdaterScheduleFlags::DEFAULT_UPDATER_MASK : 0ULL;
    round_flags_.reset_for_round(static_cast<std::size_t>(catalog_.slot_count), initial_mask);
}

std::shared_ptr<UpdaterRoundRequest> AutoFight::_build_round_request(
        const UpdaterScheduleFlags& flags,
        const ScreenshotFrame& frame
)
{
    auto req = std::make_shared<UpdaterRoundRequest>();
    static_cast<UpdaterScheduleFlags&>(*req) = flags;
    req->round_id = round_cnt_;
    req->frame = frame;
    req->feature_context = session_->make_feature_context(false);
    if (!session_->has_live_device()) {
        if (req->feature_context.image_resource_prefix.empty()) {
            req->feature_context.image_resource_prefix = catalog_.image_resource_prefix;
        }
        if (req->feature_context.rgb_feature_key.empty() ||
            req->feature_context.rgb_feature_key == "default") {
            req->feature_context.rgb_feature_key = catalog_.server.empty()
                    ? std::string("default")
                    : (catalog_.server + "_" + catalog_.language);
        }
        req->feature_context.screen_ratio = frame.screen_ratio();
    }
    req->feature_context.frame = frame;
    req->prior_skills = snapshot_.skills;
    return req;
}

std::vector<std::uint8_t> AutoFight::_collect_sorted_updater_indices(const UpdaterScheduleFlags& flags) const
{
    std::vector<std::uint8_t> indices;
    indices.reserve(updaters_.size());
    for (std::size_t i = 0; i < updaters_.size(); ++i) {
        if (updaters_[i] && ((1ULL << i) & flags.updater_mask)) {
            indices.push_back(static_cast<std::uint8_t>(i));
        }
    }
    std::sort(indices.begin(), indices.end(), [this, &flags](std::uint8_t a, std::uint8_t b) {
        return updaters_[a]->estimated_time_cost(flags) < updaters_[b]->estimated_time_cost(flags);
    });
    return indices;
}

void AutoFight::update_data()
{
    const auto ordered = _collect_sorted_updater_indices(round_flags_);
    if (ordered.empty()) {
        return;
    }

    ++round_cnt_;
    const ScreenshotFrame frame = session_->latest_frame();
    const auto req = _build_round_request(round_flags_, frame);

    (void)scheduler_->run_round(
            ordered,
            req,
            [this](std::uint8_t idx, const UpdaterRoundRequest& round_req) {
                return updaters_[idx]->update(round_req);
            },
            [this](const CompletedUpdate& item) {
                apply_updater_result(snapshot_, item.result);
                return false;
            },
            [this](std::uint8_t idx, const std::string& err) {
                BAAS_LOG_ERROR(
                        kLog,
                        "autofight.updater_error",
                        "updater",
                        updaters_[idx]->data_name(),
                        "error",
                        err
                );
            }
    );
}

void AutoFight::display_screenshot_extracted_data()
{
    for (std::size_t i = 0; i < updaters_.size(); ++i) {
        if (updaters_[i] && ((1ULL << i) & round_flags_.updater_mask)) {
            updaters_[i]->display_data(snapshot_);
        }
    }
}

void AutoFight::set_event_sink(std::shared_ptr<RuntimeEventSink> sink) noexcept
{
    event_sink_ = std::move(sink);
    if (event_sink_) {
        event_sink_->set_workflow_identity(
                workflow_name,
                std::string(workflow_resource_identity())
        );
    }
}

void AutoFight::set_cancel_reason_provider(CancelReasonProvider provider) noexcept
{
    cancel_reason_provider_ = std::move(provider);
}

void AutoFight::init_workflow(const std::filesystem::path& name)
{
    _resolve_workflow_path(name);
    _load_and_apply_workflow();
}

void AutoFight::init_workflow_file(const std::filesystem::path& explicit_path)
{
    workflow_path = explicit_path;
    const auto stem_u8 = explicit_path.stem().u8string();
    workflow_name.assign(stem_u8.begin(), stem_u8.end());
    BAAS_LOG_INFO(kLog, "autofight.workflow_load", "name", workflow_name, "path", workflow_path);
    _load_and_apply_workflow();
}

void AutoFight::_load_and_apply_workflow()
{
    const std::string resolved_server = session_->server();
    const std::string resolved_language = session_->language();
    const WorkflowParseOptions options{
        .EmulatorServer = resolved_server,
        .EmulatorLanguage = resolved_language,
    };
    const auto workflow = parse_workflow_file(workflow_path, options);
    for (const auto& diagnostic : workflow.Errors) {
        if (diagnostic.severity == DiagnosticSeverity::ERROR_DIAGNOSTIC) {
            BAAS_LOG_ERROR(
                    kLog,
                    "autofight.workflow_diagnostic",
                    "code",
                    diagnostic.code,
                    "path",
                    diagnostic.path,
                    "message",
                    diagnostic.message
            );
        } else {
            BAAS_LOG_WARN(
                    kLog,
                    "autofight.workflow_diagnostic",
                    "code",
                    diagnostic.code,
                    "path",
                    diagnostic.path,
                    "message",
                    diagnostic.message
            );
        }
    }
    if (workflow.has_errors()) {
        throw ValueError("Invalid Workflow");
    }

    catalog_.clear();
    catalog_.battle_type = *workflow.battle_type;
    catalog_.server = resolved_server;
    catalog_.language = resolved_language;
    catalog_.image_resource_prefix = session_->image_resource_prefix();

    if (event_sink_) {
        event_sink_->set_workflow_identity(workflow_name, workflow_resources().identity);
    }
    const auto model = BAAS_YOLO_MODEL_DIR / utf8_to_path(workflow.yolo->model);
    if (needs_object_positions(workflow) && !std::filesystem::is_regular_file(model)) {
        const MissingAssetError error(path_to_utf8(model));
        if (event_sink_) {
            event_sink_->emit_missing_yolo(error.what());
        }
        throw error;
    }
    _init_skills(workflow.formation, true);
    _init_data_updaters(workflow);
    _bind_workflow_graph(workflow);
}

void AutoFight::init_workflow_from_model(
        const WorkflowModel& workflow,
        std::vector<std::unique_ptr<BaseDataUpdater>> custom_updaters
)
{
    if (workflow.has_errors()) {
        throw ValueError("Invalid Workflow");
    }
    _wait_d_update_running_thread_end();
    catalog_.clear();
    catalog_.battle_type = workflow.battle_type.value_or("normal");
    catalog_.all_possible_obj_names = workflow.formation.front.value_or(std::vector<std::string>{});
    for (std::size_t i = 0; i < catalog_.all_possible_obj_names.size(); ++i) {
        const int idx = static_cast<int>(i);
        catalog_.all_possible_obj_idx.push_back(idx);
        catalog_.obj_name_to_index_map[catalog_.all_possible_obj_names[i]] = idx;
    }

    _init_skills(workflow.formation, false);
    for (const int idx : catalog_.all_possible_obj_idx) {
        snapshot_.obj_last_appeared_pos[idx] = std::nullopt;
    }

    cost_updater_ = nullptr;
    updaters_ = std::move(custom_updaters);
    round_flags_.reset_for_round(static_cast<std::size_t>(catalog_.slot_count), 0);
    _bind_workflow_graph(workflow);
    if (event_sink_) {
        event_sink_->set_workflow_identity(
                workflow_name.empty() ? std::string("inline") : workflow_name,
                workflow_resources().identity
        );
    }
}

void AutoFight::_bind_workflow_graph(const WorkflowModel& workflow)
{
    _cond_name_idx_map.clear();
    _state_name_idx_map.clear();
    for (const auto& [condition_name, ignored] : workflow.conditions) {
        _cond_name_idx_map.emplace(condition_name, _cond_name_idx_map.size());
    }
    for (const auto& [state_name, ignored] : workflow.states) {
        _state_name_idx_map.emplace(state_name, _state_name_idx_map.size());
    }
    _init_all_cond(workflow.conditions);
    _init_actions(workflow.actions);
    _init_all_state(workflow);
}

void AutoFight::_init_single_skill_template(const std::string& skill_name)
{
    skill_template tmpl;
    tmpl.name = skill_name;

    const auto profile = catalog_.server + "." + catalog_.language;
    const auto& templates = workflow_resources().skills.at(profile).at(skill_name);
    template_info t_info;
    std::string res_ptr;
    BAASImage img;

    for (const auto& group : templates.active) {
        if (resource->resolve_key(catalog_.image_resource_prefix, group, skill_name, res_ptr)) {
            resource->get(res_ptr, img);
        } else {
            BAAS_LOG_WARN(kLog, "autofight.skill_template_missing", "key", res_ptr);
            continue;
        }
        t_info.template_image = img.image;
        t_info.mean_rgb = img.mean_rgb;
        tmpl.skill_active_templates.push_back(t_info);
    }

    for (const auto& group : templates.inactive) {
        if (resource->resolve_key(catalog_.image_resource_prefix, group, skill_name, res_ptr)) {
            resource->get(res_ptr, img);
        } else {
            BAAS_LOG_WARN(kLog, "autofight.skill_template_missing", "key", res_ptr);
            continue;
        }
        t_info.template_image = img.image;
        t_info.mean_rgb = img.mean_rgb;
        tmpl.skill_inactive_templates.push_back(t_info);
    }

    if (tmpl.skill_active_templates.empty() && tmpl.skill_inactive_templates.empty()) {
        BAAS_LOG_ERROR(kLog, "autofight.skill_no_templates", "skill", skill_name);
        throw ValueError("Skill Template Not Found");
    }

    BAAS_LOG_INFO(
            kLog,
            "autofight.skill_loaded",
            "skill",
            skill_name,
            "index",
            catalog_.all_possible_skills.size(),
            "active_count",
            tmpl.skill_active_templates.size(),
            "inactive_count",
            tmpl.skill_inactive_templates.size()
    );

    catalog_.all_possible_skills.push_back(std::move(tmpl));
}

void AutoFight::_resolve_workflow_path(const std::filesystem::path& name)
{
    if (name.empty()) {
        const BAASUserConfig* user_cfg = session_->user_config();
        if (user_cfg == nullptr) {
            throw ValueError("Workflow name not provided and session has no user config.");
        }
        workflow_name = user_cfg->getString("/auto_fight/workflow_name");
        workflow_path = user_cfg->getPath("/auto_fight/workflow_name");
    } else {
        workflow_name = BAASTextUtil::path_to_utf8(name);
        workflow_path = name;
    }
    workflow_path += ".json";

    workflow_path = BAAS_AUTO_FIGHT_WORKFLOW_DIR / workflow_path;
    BAAS_LOG_INFO(kLog, "autofight.workflow_load", "name", workflow_name, "path", workflow_path);
}

void AutoFight::_init_skills(const FormationConfig& formation, bool load_templates)
{
    if (load_templates) {
        BAAS_LOG_INFO(kLog, "autofight.skills_init_start", "count", formation.all_appeared_skills->size());
    }
    catalog_.skill_name_to_index_map.clear();
    catalog_.all_possible_skills.clear();
    const auto& names = *formation.all_appeared_skills;
    for (std::size_t i = 0; i < names.size(); ++i) {
        catalog_.skill_name_to_index_map.emplace(names[i], static_cast<int>(i));
        if (load_templates) {
            _init_single_skill_template(names[i]);
        } else {
            catalog_.all_possible_skills.push_back(skill_template{.name = names[i]});
        }
    }
    catalog_.slot_count = *formation.slot_count;
    snapshot_.init_slots(catalog_.slot_count);
    round_flags_.reset_for_round(static_cast<std::size_t>(catalog_.slot_count));
}

void AutoFight::_init_all_cond(
        const std::map<std::string, std::optional<ConditionConfig>>& conditions
)
{
    all_cond.clear();
    all_cond.reserve(conditions.size());
    for (const auto& [name, cond_cfg] : conditions) {
        all_cond.push_back(create_baas_condition(
                *cond_cfg, catalog_.skill_name_to_index_map, _cond_name_idx_map));
    }
    _cond_checked.assign(all_cond.size(), false);
    _cond_self_matched.assign(all_cond.size(), std::nullopt);
    _cond_is_matched_recorder.assign(all_cond.size(), std::nullopt);
}

void AutoFight::display_all_cond_info() const noexcept
{
    if (!kLog.should_log(BAASLogLevel::DEBUG)) {
        return;
    }
    display_cond_idx_name_map();
    BAAS_LOG_DEBUG(kLog, "autofight.conditions_summary", "count", _cond_name_idx_map.size());
    const ConditionLogCallback log_fn = [](const std::string& line) {
        BAAS_LOG_DEBUG(kLog, "autofight.condition_detail", "detail", line);
    };
    for (const auto& cond : _cond_name_idx_map) {
        BAAS_LOG_DEBUG(kLog, "autofight.condition_entry", "name", cond.first, "index", cond.second);
        all_cond[cond.second]->display(log_fn);
    }
}

void AutoFight::display_cond_idx_name_map() const noexcept
{
    if (!kLog.should_log(BAASLogLevel::DEBUG)) {
        return;
    }
    for (const auto& cond : _cond_name_idx_map) {
        BAAS_LOG_DEBUG(kLog, "autofight.condition_map", "index", cond.second, "name", cond.first);
    }
}

void AutoFight::_init_all_state(const WorkflowModel& workflow)
{
    start_state_name = *workflow.start_state;
    _curr_state_idx = _state_name_idx_map.at(start_state_name);
    all_states.clear();
    all_states.reserve(workflow.states.size());
    for (const auto& [name, state_cfg] : workflow.states) {
        all_states.emplace_back(name, *state_cfg, _actions->name_indices(),
                _cond_name_idx_map, _state_name_idx_map);
    }
}

void AutoFight::display_all_state() const noexcept
{
    if (!kLog.should_log(BAASLogLevel::DEBUG)) {
        return;
    }
    display_state_idx_name_map();
    BAAS_LOG_DEBUG(kLog, "autofight.states_summary", "count", all_states.size());
    for (std::size_t i = 0; i < all_states.size(); ++i) {
        BAAS_LOG_DEBUG(
                kLog,
                "autofight.state_entry",
                "index",
                i,
                "name",
                all_states[i].name,
                "transition_count",
                all_states[i].transitions.size(),
                "has_action",
                all_states[i].act_id.has_value(),
                "has_default",
                all_states[i].default_trans.has_value(),
                "has_action_fail",
                all_states[i].act_fail_trans.has_value(),
                "desc",
                all_states[i].desc
        );
        for (const auto& tran : all_states[i].transitions) {
            BAAS_LOG_DEBUG(
                    kLog,
                    "autofight.state_transition_edge",
                    "state",
                    all_states[i].name,
                    "cond_idx",
                    tran.cond_idx,
                    "next_idx",
                    tran.next_sta_idx
            );
        }
    }
}

void AutoFight::display_state_idx_name_map() const noexcept
{
    if (!kLog.should_log(BAASLogLevel::DEBUG)) {
        return;
    }
    for (const auto& state : _state_name_idx_map) {
        BAAS_LOG_DEBUG(kLog, "autofight.state_map", "index", state.second, "name", state.first);
    }
}

void AutoFight::start_state_transition(bool skip_enter_fight)
{
    BAAS_LOG_INFO(kLog, "autofight.start", "skip_enter_fight", skip_enter_fight);
    try {
        if (skip_enter_fight) {
            ensure_fighting_page();
        } else {
            session_->capture_screenshot_and_reset_features();
            if (!session_->at_fight_page()) {
                const std::string form_key =
                        session_->image_resource_prefix() + "total_assault.formation";
                if (resource != nullptr && resource->is_loaded(form_key)) {
                    enter_fight();
                } else {
                    ensure_fighting_page();
                }
            }
        }
        if (cost_updater_ != nullptr && cost_updater_->get_detect_max_cost_when() == "enter_fight") {
            const ScreenshotFrame frame = session_->latest_frame();
            cost_updater_->detect_max_cost(frame.canonical_1280(), session_->make_feature_context(false));
        }
    } catch (const BAASRunCancelledError& e) {
        if (event_sink_) {
            const std::string curr = (_curr_state_idx < all_states.size())
                    ? all_states[_curr_state_idx].name
                    : start_state_name;
            event_sink_->emit_run_cancelled(curr, e.what());
        }
        throw;
    } catch (const HumanTakeOverError& e) {
        if (event_sink_) {
            const std::string curr = (_curr_state_idx < all_states.size())
                    ? all_states[_curr_state_idx].name
                    : start_state_name;
            if (cancel_reason_provider_) {
                if (const auto reason = cancel_reason_provider_(); reason.has_value()) {
                    event_sink_->emit_run_cancelled(
                            curr,
                            reason->empty() ? std::string(e.what()) : *reason
                    );
                    throw;
                }
            }
            event_sink_->emit_run_failed(curr, e.what());
        }
        throw;
    } catch (const std::exception& e) {
        if (event_sink_) {
            const std::string curr = (_curr_state_idx < all_states.size())
                    ? all_states[_curr_state_idx].name
                    : start_state_name;
            event_sink_->emit_run_failed(curr, e.what());
        }
        throw;
    }
    _start_state_transition_loop();
}

void AutoFight::run_state_transition_loop()
{
    _start_state_transition_loop();
}

void AutoFight::ensure_fighting_page()
{
    if (!session_->has_live_device()) {
        return;
    }
    const long long start_ms = BAASChronoUtil::getCurrentTimeMS();
    constexpr long long kFightHudTimeoutMs = 30000;
    while (true) {
        _ensure_running();
        session_->capture_screenshot_and_reset_features();
        if (session_->at_fight_page()) {
            return;
        }
        if (BAASChronoUtil::getCurrentTimeMS() - start_ms >= kFightHudTimeoutMs) {
            throw GameStuckError("Timed out waiting for battle HUD (fight_pause-button_appear).");
        }
    }
}

void AutoFight::enter_fight()
{
    BAAS_LOG_INFO(kLog, "autofight.enter_fight");
    session_->solve_procedure("UI-FROM_PAGE_formation_TO_PAGE_fighting", true);
}

void AutoFight::restart_fight(bool update_room_left_time)
{
    BAAS_LOG_INFO(kLog, "autofight.restart_fight");
    _wait_d_update_running_thread_end();
    session_->solve_procedure("UI-GO-TO_fight_pause_page", true);
    if (update_room_left_time) {
        // Reserved for room timer refresh.
    }
    snapshot_.last_rel_skill_slot_idx.clear();
    session_->solve_procedure("fight_execute_restart", true);
    snapshot_.reset_all();
}

bool AutoFight::_state_start_trans_cond_j_loop()
{
    const StateExitDrainGuard drain_guard{scheduler_.get()};
    _state_reset_all_cond();
    _state_cond_j_start_t = BAASChronoUtil::getCurrentTimeMS();
    _state_cond_j_loop_running_flg = true;

    while (_state_cond_j_loop_running_flg) {
        _ensure_running();
        _state_update_cond_j_loop_start_t();

        if (!_state_cond_timeout_update()) {
            _state_flg_all_trans_cond_dissatisfied = true;
            return _try_default_trans();
        }

        ScreenshotFrame round_frame;
        if (!session_->next_fight_frame(round_frame)) {
            continue;
        }

        _state_set_d_update_flags();
        const auto ordered = _collect_sorted_updater_indices(round_flags_);
        if (ordered.empty()) {
            _state_cond_j();
            if (_state_trans_next_state_idx.has_value()) {
                return true;
            }
            if (_state_flg_all_trans_cond_dissatisfied) {
                return _try_default_trans();
            }
            continue;
        }

        const auto req = _build_round_request(round_flags_, round_frame);
        bool decided = false;
        bool should_transit = false;

        (void)scheduler_->run_round(
                ordered,
                req,
                [this](std::uint8_t idx, const UpdaterRoundRequest& round_req) {
                    return updaters_[idx]->update(round_req);
                },
                [this, &decided, &should_transit](const CompletedUpdate& item) {
                    apply_updater_result(snapshot_, item.result);
                    _state_cond_j();
                    if (_state_trans_next_state_idx.has_value()) {
                        decided = true;
                        should_transit = true;
                        return true;
                    }
                    if (_state_flg_all_trans_cond_dissatisfied) {
                        decided = true;
                        should_transit = _try_default_trans();
                        return true;
                    }
                    return false;
                },
                [this](std::uint8_t idx, const std::string& err) {
                    BAAS_LOG_ERROR(
                            kLog,
                            "autofight.updater_error",
                            "updater",
                            updaters_[idx]->data_name(),
                            "error",
                            err
                    );
                }
        );

        if (decided) {
            return should_transit;
        }

        // Per-frame recognition dump short-circuits at TRACE level when TRACE is disabled.
        display_screenshot_extracted_data();
    }
    return false;
}

void AutoFight::_execute_state_transition()
{
    _wait_d_update_running_thread_end();
    const std::uint64_t next_idx = _state_trans_next_state_idx.value();
    BAAS_LOG_INFO(
            kLog,
            "autofight.state_transition",
            "from",
            all_states[_curr_state_idx].name,
            "to",
            all_states[next_idx].name
    );
    _curr_state_idx = next_idx;
}

void AutoFight::_state_reset_all_cond()
{
    _state_flg_all_trans_cond_dissatisfied = false;
    _state_trans_next_state_idx.reset();
    _state_trans_cond_list_idx.reset();
    std::fill(_cond_self_matched.begin(), _cond_self_matched.end(), std::nullopt);
    std::fill(_cond_is_matched_recorder.begin(), _cond_is_matched_recorder.end(), std::nullopt);

    for (const auto& cond : all_cond) {
        cond->reset_state();
    }
}

bool AutoFight::_state_cond_timeout_update()
{
    std::fill(_cond_checked.begin(), _cond_checked.end(), false);

    bool f_has_pending_cond = false;
    for (const auto& trans : all_states[_curr_state_idx].transitions) {
        if (!_cond_is_pending(trans.cond_idx) || _cond_checked[trans.cond_idx]) {
            continue;
        }
        if (_recursive_check_cond_timeout(trans.cond_idx)) {
            f_has_pending_cond = true;
        }
    }
    return f_has_pending_cond;
}

void AutoFight::_start_state_transition_loop()
{
    if (event_sink_ && _curr_state_idx < all_states.size()) {
        event_sink_->emit_run_started(all_states[_curr_state_idx].name);
    }

    try {
        while (true) {
            _ensure_running();
            const std::string curr_name = all_states[_curr_state_idx].name;
            if (all_states[_curr_state_idx].act_id.has_value()) {
                const std::uint64_t act_id = all_states[_curr_state_idx].act_id.value();
                const std::string& act_name = _actions->action_name(act_id);
                if (event_sink_) {
                    event_sink_->emit_action_started(curr_name, act_name);
                }
                const bool act_ret = _actions->_execute(act_id);
                if (event_sink_) {
                    event_sink_->emit_action_completed(curr_name, act_name, act_ret);
                }
                if (!act_ret && all_states[_curr_state_idx].act_fail_trans.has_value()) {
                    BAAS_LOG_INFO(
                            kLog,
                            "autofight.action_fail_transition",
                            "state",
                            curr_name,
                            "action",
                            act_name
                    );
                    _state_trans_next_state_idx = all_states[_curr_state_idx].act_fail_trans.value();
                    _state_trans_cond_list_idx.reset();
                    const std::string next_name = all_states[_state_trans_next_state_idx.value()].name;
                    if (event_sink_) {
                        event_sink_->emit_transition_selected(
                                curr_name,
                                next_name,
                                "action-fail",
                                std::nullopt
                        );
                    }
                    _execute_state_transition();
                    if (event_sink_) {
                        event_sink_->emit_state_entered(next_name);
                    }
                    continue;
                }
            }

            if (!_state_start_trans_cond_j_loop()) {
                break;
            }

            assert(_state_trans_next_state_idx.has_value());
            const std::string next_name = all_states[_state_trans_next_state_idx.value()].name;
            if (event_sink_) {
                const bool is_cond = _state_trans_cond_list_idx.has_value();
                event_sink_->emit_transition_selected(
                        curr_name,
                        next_name,
                        is_cond ? "condition" : "default",
                        _state_trans_cond_list_idx
                );
            }
            _execute_state_transition();
            if (event_sink_) {
                event_sink_->emit_state_entered(next_name);
            }
        }
    } catch (const BAASRunCancelledError& e) {
        if (event_sink_) {
            const std::string curr = (_curr_state_idx < all_states.size())
                    ? all_states[_curr_state_idx].name
                    : start_state_name;
            event_sink_->emit_run_cancelled(curr, e.what());
        }
        throw;
    } catch (const HumanTakeOverError& e) {
        if (event_sink_) {
            const std::string curr = (_curr_state_idx < all_states.size())
                    ? all_states[_curr_state_idx].name
                    : start_state_name;
            if (cancel_reason_provider_) {
                if (const auto reason = cancel_reason_provider_(); reason.has_value()) {
                    event_sink_->emit_run_cancelled(
                            curr,
                            reason->empty() ? std::string(e.what()) : *reason
                    );
                    throw;
                }
            }
            event_sink_->emit_run_failed(curr, e.what());
        }
        throw;
    } catch (const std::exception& e) {
        if (event_sink_) {
            const std::string curr = (_curr_state_idx < all_states.size())
                    ? all_states[_curr_state_idx].name
                    : start_state_name;
            event_sink_->emit_run_failed(curr, e.what());
        }
        throw;
    }

    if (event_sink_ && _curr_state_idx < all_states.size()) {
        event_sink_->emit_run_completed(all_states[_curr_state_idx].name);
    }
}

void AutoFight::_state_cond_j()
{
    std::fill(_cond_checked.begin(), _cond_checked.end(), false);
    const auto route = select_baas_workflow_route(
            all_states[_curr_state_idx].transitions,
            [](const auto& transition) { return transition.cond_idx; },
            [](const auto& transition) { return transition.next_sta_idx; },
            [this](std::uint64_t condition_index) {
                if (!_cond_is_pending(condition_index)) {
                    return _cond_is_satisfied(condition_index)
                            ? WorkflowConditionResult::SATISFIED
                            : WorkflowConditionResult::DISSATISFIED;
                }
                if (_cond_checked[condition_index]) {
                    return WorkflowConditionResult::DISSATISFIED;
                }
                const auto recursive = _recursive_cond_j(condition_index);
                if (!recursive) {
                    return WorkflowConditionResult::PENDING;
                }
                return *recursive
                        ? WorkflowConditionResult::SATISFIED
                        : WorkflowConditionResult::DISSATISFIED;
            });
    _state_trans_next_state_idx = route.condition_transition;
    _state_trans_cond_list_idx = route.transition_index;
    _state_flg_all_trans_cond_dissatisfied = route.all_conditions_dissatisfied;
}

std::optional<bool> AutoFight::_recursive_cond_j(std::uint64_t cond_idx)
{
    return evaluate_baas_condition_recursive(
            all_cond,
            cond_idx,
            snapshot_,
            _cond_is_matched_recorder,
            _cond_self_matched,
            _cond_checked
    );
}

void AutoFight::_state_set_d_update_flags()
{
    std::fill(_cond_checked.begin(), _cond_checked.end(), false);
    const std::uint64_t base_mask = (session_->has_live_device() && d_updater_map.contains("object_position"))
            ? UpdaterScheduleFlags::DEFAULT_UPDATER_MASK
            : 0ULL;
    round_flags_.reset_for_round(static_cast<std::size_t>(catalog_.slot_count), base_mask);
    ++round_cnt_;
    snapshot_.reset_round_skills();

    for (const auto& tran : all_states[_curr_state_idx].transitions) {
        if (!_cond_is_pending(tran.cond_idx) || _cond_checked[tran.cond_idx]) {
            continue;
        }
        _recursive_set_d_update_flags(tran.cond_idx);
    }
}

bool AutoFight::_recursive_check_cond_timeout(std::uint64_t cond_idx)
{
    _cond_checked[cond_idx] = true;
    BaseCondition* cond = all_cond[cond_idx].get();

    if (!_cond_self_matched[cond_idx].has_value()) {
        if (_state_cond_j_elapsed_t >= cond->get_timeout()) {
            _cond_is_matched_recorder[cond_idx] = false;
            return false;
        }
    }

    if (cond->has_and_cond()) {
        for (const auto& and_cond : cond->get_and_cond()) {
            if (!_cond_is_pending(and_cond) || _cond_checked[and_cond]) {
                continue;
            }
            if (!_recursive_check_cond_timeout(and_cond)) {
                _cond_is_matched_recorder[cond_idx] = false;
                return false;
            }
        }
    }

    if (cond->has_or_cond()) {
        for (const auto& or_cond : cond->get_or_cond()) {
            if (!_cond_is_pending(or_cond) || _cond_checked[or_cond]) {
                continue;
            }
            _recursive_check_cond_timeout(or_cond);
        }
    }

    return true;
}

void AutoFight::_state_update_cond_j_loop_start_t()
{
    _state_cond_j_loop_start_t = BAASChronoUtil::getCurrentTimeMS();
    _state_cond_j_elapsed_t = _state_cond_j_loop_start_t - _state_cond_j_start_t;
}

void AutoFight::_recursive_set_d_update_flags(std::uint64_t cond_idx)
{
    _cond_checked[cond_idx] = true;
    if (!_cond_self_matched[cond_idx].has_value()) {
        all_cond[cond_idx]->set_d_update_flag(round_flags_);
    }

    if (all_cond[cond_idx]->has_and_cond()) {
        for (const auto& and_cond : all_cond[cond_idx]->get_and_cond()) {
            if (!_cond_is_pending(and_cond) || _cond_checked[and_cond]) {
                continue;
            }
            _recursive_set_d_update_flags(and_cond);
        }
    }

    if (all_cond[cond_idx]->has_or_cond()) {
        for (const auto& or_cond : all_cond[cond_idx]->get_or_cond()) {
            if (!_cond_is_pending(or_cond) || _cond_checked[or_cond]) {
                continue;
            }
            _recursive_set_d_update_flags(or_cond);
        }
    }
}

void AutoFight::_wait_d_update_running_thread_end()
{
    if (scheduler_) {
        scheduler_->drain_in_flight();
    }
}

bool AutoFight::_try_default_trans()
{
    BAAS_LOG_DEBUG(
            kLog,
            "autofight.try_default_transition",
            "state",
            all_states[_curr_state_idx].name,
            "has_default",
            all_states[_curr_state_idx].default_trans.has_value()
    );
    if (all_states[_curr_state_idx].default_trans.has_value()) {
        _state_trans_cond_list_idx.reset();
        _state_trans_next_state_idx = all_states[_curr_state_idx].default_trans.value();
        return true;
    }
    return false;
}

void AutoFight::_init_actions(const std::map<std::string, std::optional<ActionConfig>>& actions)
{
    _actions = std::make_unique<auto_fight_act>(*action_context_);
    _actions->_init_all_act(actions);
}

void AutoFight::update_screenshot()
{
    const bool trace = kLog.should_log(BAASLogLevel::TRACE);
    const auto t_start = trace ? BAASChronoUtil::getCurrentTimeMS() : 0LL;
    session_->capture_screenshot_and_reset_features();
    if (trace) {
        const auto t_end = BAASChronoUtil::getCurrentTimeMS();
        BAAS_LOG_TRACE(kLog, "autofight.screenshot_updated", "elapsed_ms", t_end - t_start);
    }
}

BAAS_NAMESPACE_END
