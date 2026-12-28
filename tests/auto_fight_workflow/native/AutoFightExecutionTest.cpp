// Compile-time boundary verification: decoupled auto_fight component headers must not pull in BAAS.h.
#include "module/auto_fight/BattleSessionContext.h"
#include "module/auto_fight/actions/base_handler.h"
#include "module/auto_fight/auto_fight.h"
#include "module/auto_fight/conditions/BaseCondition.h"
#include "module/auto_fight/screenshot_data/BaseDataUpdater.h"
#if defined(BAAS_CPP_BAAS_H_) || defined(BAAS_BAAS_H_)
#error "AutoFight session context, condition, updater, action, and auto_fight headers must not include BAAS.h"
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <iostream>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

#include <nlohmann/json.hpp>
#include <opencv2/imgproc.hpp>

#include "BAASExceptions.h"
#include "BAASGlobals.h"
#include "BAASImageResource.h"
#include "RuntimePaths.h"
#include "ScreenshotFrame.h"
#include "config/BAASStaticConfig.h"
#include "config/BAASUserConfig.h"
#include "feature/BAASFeature.h"
#include "module/auto_fight/BattleUpdaterScheduler.h"
#include "module/auto_fight/RuntimeEventSink.h"
#include "module/auto_fight/actions/skill_handler.h"
#include "module/auto_fight/screenshot_data/BattleTimeUpdater.h"
#include "module/auto_fight/screenshot_data/BossHealthUpdater.h"
#include "module/auto_fight/screenshot_data/CostUpdater.h"
#include "module/auto_fight/screenshot_data/SkillCostUpdater.h"
#include "module/auto_fight/screenshot_data/SkillNameUpdater.h"
#include "module/auto_fight/workflow/WorkflowParser.h"
#include "module/auto_fight/workflow/WorkflowResources.h"
#include "ocr_server/IOcrBackend.h"
#include "utils/BAASImageUtil.h"
#include "yolo/BAAS_yolo.h"

namespace {

using namespace baas;
using Json = nlohmann::json;

void require(bool cond, const std::string& msg)
{
    if (!cond) {
        throw std::runtime_error("AutoFightExecutionTest failed: " + msg);
    }
}

class LatchGate {
public:
    explicit LatchGate(int expected) : remaining_(expected)
    {
    }

    void arrive_and_wait()
    {
        std::unique_lock<std::mutex> lock(mutex_);
        if (--remaining_ <= 0) {
            cv_.notify_all();
            return;
        }
        cv_.wait(lock, [&]() { return remaining_ <= 0; });
    }

private:
    std::mutex mutex_;
    std::condition_variable cv_;
    int remaining_;
};

class SignalEvent {
public:
    void set()
    {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            signaled_ = true;
        }
        cv_.notify_all();
    }

    void wait()
    {
        std::unique_lock<std::mutex> lock(mutex_);
        cv_.wait(lock, [&]() { return signaled_; });
    }

private:
    std::mutex mutex_;
    std::condition_variable cv_;
    bool signaled_ = false;
};

// 1. Verify simultaneous multi-producer completions in the same round are all queued and applied.
void test_multi_producer_same_round_completions()
{
    BattleUpdaterScheduler scheduler(4);
    auto req = std::make_shared<UpdaterRoundRequest>();
    req->round_id = 1;

    LatchGate simultaneous_finish(3);
    BattleSnapshot snapshot;
    snapshot.init_slots(3);
    int completion_callbacks = 0;

    const bool early = scheduler.run_round(
            {0, 1, 7},
            req,
            [&](std::uint8_t idx, const UpdaterRoundRequest&) -> UpdaterResult {
                simultaneous_finish.arrive_and_wait();
                if (idx == 0) {
                    return CostUpdateResult{8.5};
                }
                if (idx == 1) {
                    return BossHealthUpdateResult{true, true, 500000LL, 1000000LL};
                }
                return BattleTimeUpdateResult{123450};
            },
            [&](const CompletedUpdate& item) {
                ++completion_callbacks;
                apply_updater_result(snapshot, item.result);
                return false;
            }
    );

    require(!early, "all 3 updaters complete without early exit");
    require(completion_callbacks == 3, "every concurrent same-round completion delivered");
    require(snapshot.cost == 8.5, "CostUpdateResult preserved");
    require(snapshot.boss_current_health == 500000LL && snapshot.boss_max_health == 1000000LL,
            "BossHealthUpdateResult preserved");
    require(snapshot.fight_left_time_ms == 123450, "BattleTimeUpdateResult preserved");
}

// 2. Verify stale round-1 completion racing with round-2 completion is discarded,
//    updater 6 is never double-submitted while in-flight, and UpdaterRoundRequest stays immutable.
void test_stale_round_race_and_immutable_round_request()
{
    BattleUpdaterScheduler scheduler(3);
    BattleSnapshot snapshot;
    snapshot.init_slots(3);
    snapshot.obj_last_appeared_pos[0] = std::nullopt;

    auto req1 = std::make_shared<UpdaterRoundRequest>();
    req1->round_id = 10;
    req1->frame = ScreenshotFrame::from_unique_mat(cv::Mat(16, 16, CV_8UC3, cv::Scalar(77, 77, 77)), 10, 0);
    req1->each_slot_possible_templates = {{0, 1}, {2}, {}};
    req1->stop_when_skill_is_activate[1] = true;
    req1->prior_skills = {slot_skill{0, 3, false}, slot_skill{}, slot_skill{}};

    SignalEvent slow_worker_started;
    SignalEvent allow_slow_worker_finish;
    std::atomic<int> active_updater6_count{0};
    std::atomic<int> max_concurrent_updater6{0};
    std::atomic<int> updater6_invocations{0};
    std::atomic<bool> round1_snapshot_intact{false};

    // Round 10: updater 0 finishes immediately and triggers 0ms state transition while updater 6 blocks.
    const bool round1_early = scheduler.run_round(
            {6, 0},
            req1,
            [&](std::uint8_t idx, const UpdaterRoundRequest& seen_req) -> UpdaterResult {
                if (idx == 6) {
                    ++updater6_invocations;
                    const int cur = ++active_updater6_count;
                    int prev_max = max_concurrent_updater6.load();
                    while (cur > prev_max && !max_concurrent_updater6.compare_exchange_weak(prev_max, cur)) {
                    }
                    slow_worker_started.set();
                    allow_slow_worker_finish.wait();

                    // Inspect seen_req AFTER main thread has transitioned, mutated snapshot, and started Round 11.
                    const bool intact =
                            seen_req.round_id == 10 &&
                            seen_req.frame.native().at<cv::Vec3b>(0, 0) == cv::Vec3b(77, 77, 77) &&
                            seen_req.each_slot_possible_templates.size() == 3 &&
                            seen_req.each_slot_possible_templates[0] == std::vector<int>({0, 1}) &&
                            seen_req.stop_when_skill_is_activate.at(1) == true &&
                            seen_req.prior_skills[0].index == 0;
                    round1_snapshot_intact.store(intact);

                    --active_updater6_count;
                    ObjectPositionUpdateResult stale_pos;
                    stale_pos.positions[0] = DetectedObjectPosition{0, 0.99f, DetectedObjectBox{999, 888, 10, 10}};
                    return stale_pos;
                }
                slow_worker_started.wait();
                return CostUpdateResult{5.0};
            },
            [&](const CompletedUpdate& item) {
                apply_updater_result(snapshot, item.result);
                return item.updater_idx == 0 && snapshot.cost == 5.0;
            }
    );

    require(round1_early, "Round 10 returned immediately upon fast CostUpdater match");
    require(scheduler.is_in_flight(6), "slow updater 6 is still in flight after early return");

    // Mutate main-thread state and req1's caller-side source buffers; build Round 11 request.
    snapshot.reset_all();
    auto req2 = std::make_shared<UpdaterRoundRequest>();
    req2->round_id = 11;
    req2->frame = ScreenshotFrame::from_unique_mat(cv::Mat(16, 16, CV_8UC3, cv::Scalar(200, 200, 200)), 11, 0);
    req2->each_slot_possible_templates = {{}, {}, {}};

    int round2_applied = 0;
    const bool round2_early = scheduler.run_round(
            {6, 1},
            req2,
            [&](std::uint8_t idx, const UpdaterRoundRequest&) -> UpdaterResult {
                if (idx == 6) {
                    ++updater6_invocations;
                    const int cur = ++active_updater6_count;
                    int prev_max = max_concurrent_updater6.load();
                    while (cur > prev_max && !max_concurrent_updater6.compare_exchange_weak(prev_max, cur)) {
                    }
                    --active_updater6_count;
                    return std::monostate{};
                }
                // Release stale round-10 updater 6 right as round-11 updater 1 runs so both race into completed_.
                allow_slow_worker_finish.set();
                return BossHealthUpdateResult{true, false, 42000LL, std::nullopt};
            },
            [&](const CompletedUpdate& item) {
                require(item.round_id == 11, "only current round completions reach handler");
                ++round2_applied;
                apply_updater_result(snapshot, item.result);
                return false;
            }
    );

    scheduler.drain_in_flight();

    require(!round2_early, "Round 11 completed normally");
    require(round2_applied == 1, "Round 11 applied exactly updater 1 without dropping or miscounting");
    require(updater6_invocations.load() == 1, "in-flight updater 6 was not double-submitted in Round 11");
    require(max_concurrent_updater6.load() == 1, "at most 1 concurrent execution of updater 6");
    require(round1_snapshot_intact.load(), "Round 10 UpdaterRoundRequest stayed immutable across transition");
    require(!snapshot.obj_last_appeared_pos[0].has_value(), "stale Round 10 object position discarded");
    require(snapshot.boss_current_health == 42000LL, "Round 11 boss_current_health applied");
}

class StubCostUpdater final : public BaseDataUpdater {
public:
    explicit StubCostUpdater(double reported_cost)
        : BaseDataUpdater(),
          reported_cost_(reported_cost)
    {
    }

    UpdaterResult update(const UpdaterRoundRequest&) override
    {
        ++calls;
        return CostUpdateResult{reported_cost_};
    }

    double estimated_time_cost(const UpdaterScheduleFlags&) const override
    {
        return 10.0;
    }

    std::string data_name() const override
    {
        return "StubCost";
    }

    void display_data(const BattleSnapshot&) const override
    {
    }

    std::atomic<int> calls{0};

private:
    double reported_cost_;
};

class HeadlessTestActionContext final : public BattleActionContext {
public:
    explicit HeadlessTestActionContext(std::function<double()> sync_cost_fn)
        : sync_cost_fn_(std::move(sync_cost_fn))
    {
    }

    void bind(AutoFight* owner) noexcept
    {
        owner_ = owner;
    }

    [[nodiscard]] const NameIndexMap& skill_name_indices() const noexcept override
    {
        return owner_->catalog().skill_name_to_index_map;
    }

    [[nodiscard]] const NameIndexMap& object_name_indices() const noexcept override
    {
        return owner_->catalog().obj_name_to_index_map;
    }

    [[nodiscard]] BattleSnapshot& snapshot() noexcept override
    {
        return owner_->snapshot();
    }

    [[nodiscard]] const BattleSnapshot& snapshot() const noexcept override
    {
        return owner_->snapshot();
    }

    void ensure_running() override
    {
    }

    void solve_procedure(const std::string& name, bool) override
    {
        procedures.push_back(name);
    }

    void solve_procedure(const std::string& name, ProcedureResult& out, bool) override
    {
        procedures.push_back(name);
        out.matched_end_feature = "fight_auto_on";
    }

    void solve_procedure(const std::string& name, const ProcedurePatch&, bool) override
    {
        procedures.push_back(name);
    }

    void update_cost_synchronously() override
    {
        owner_->snapshot().cost = sync_cost_fn_();
    }

    std::vector<std::string> procedures;

private:
    AutoFight* owner_ = nullptr;
    std::function<double()> sync_cost_fn_;
};

WorkflowModel parse_checked_workflow(const Json& doc)
{
    const WorkflowParseOptions opts{
        .EmulatorServer = "CN",
        .EmulatorLanguage = "zh-cn",
        .error_mode = WorkflowParseErrorMode::ALL,
    };
    WorkflowModel model = parse_workflow(doc.dump(), opts);
    if (model.has_errors()) {
        std::string detail;
        for (const auto& err : model.Errors) {
            detail += err.code + "@" + err.path + ":" + err.message + "; ";
        }
        require(false, "test workflow parse error: " + detail);
    }
    return model;
}

// 3. Verify action_fail_transition short-circuits immediately when skill_handler C_decrease fails,
//    falls through when unset, and is bypassed when skill_handler C_decrease succeeds.
void test_action_fail_transition_and_skill_handler_check()
{
    // Case A: C_decrease times out (cost stays 6.0) + action_fail_transition IS set -> immediate short-circuit.
    {
        Json doc = {
            {"formation", {{"front", Json::array()}, {"all_appeared_skills", Json::array({"Ako"})}}},
            {"start_state", "cast_skill"},
            {"actions", {
                {"use_ako", Json::array({
                    {
                        {"t", "skill"},
                        {"op", "name"},
                        {"skill_n", "Ako"},
                        {"target", {{"op", "fixed"}, {"x", 640}, {"y", 360}}},
                        {"check", {{"op", "C_decrease"}, {"value", 3.0}, {"timeout", 25}}}
                    }
                })},
                {"on_fail_act", Json::array({{{"t", "acc"}, {"op", "2"}}})},
                {"wrong_act", Json::array({{{"t", "acc"}, {"op", "1"}}})}
            }},
            {"conditions", {
                {"cost_over_1", {{"type", "cost"}, {"op", "over"}, {"value", 1.0}, {"timeout", 5000}}}
            }},
            {"states", {
                {"cast_skill", {
                    {"action", "use_ako"},
                    {"transitions", Json::array({{{"condition", "cost_over_1"}, {"next", "wrong_cond_state"}}})},
                    {"default_transition", "wrong_default_state"},
                    {"action_fail_transition", "recover_state"}
                }},
                {"recover_state", {{"action", "on_fail_act"}}},
                {"wrong_cond_state", {{"action", "wrong_act"}}},
                {"wrong_default_state", {{"action", "wrong_act"}}}
            }}
        };

        auto ctx = std::make_unique<HeadlessTestActionContext>([]() { return 6.0; });
        auto* raw_ctx = ctx.get();
        int condition_frames = 0;
        AutoFight fight(
                std::move(ctx),
                AutoFight::HeadlessHooks{
                    .ensure_running = []() {},
                    .next_fight_frame = [&](cv::Mat& out) {
                        ++condition_frames;
                        out = cv::Mat(8, 8, CV_8UC3, cv::Scalar(0, 0, 0));
                        return true;
                    }
                },
                2
        );
        raw_ctx->bind(&fight);

        auto stub_cost = std::make_unique<StubCostUpdater>(6.0);
        auto* raw_cost = stub_cost.get();
        std::vector<std::unique_ptr<BaseDataUpdater>> updaters;
        updaters.push_back(std::move(stub_cost));

        fight.init_workflow_from_model(parse_checked_workflow(doc), std::move(updaters));
        fight.snapshot().cost = 6.0;
        fight.snapshot().skill_last_detect[0].index = 0;

        fight.run_state_transition_loop();

        require(fight.current_state_name() == "recover_state",
                "short-circuited directly to action_fail_transition target");
        require(condition_frames == 0 && raw_cost->calls.load() == 0,
                "bypassed _state_start_trans_cond_j_loop on action_fail_transition");
        require(!raw_ctx->procedures.empty() && raw_ctx->procedures.back() == "fight_set_acc_phase_2",
                "executed target state's action after action_fail_transition");
    }

    // Case B: C_decrease times out + action_fail_transition NOT set -> falls through to normal transitions.
    {
        Json doc = {
            {"formation", {{"front", Json::array()}, {"all_appeared_skills", Json::array({"Ako"})}}},
            {"start_state", "cast_skill"},
            {"actions", {
                {"use_ako", Json::array({
                    {
                        {"t", "skill"},
                        {"op", "auto"},
                        {"check", {{"op", "C_decrease"}, {"value", 3.0}, {"timeout", 25}}}
                    }
                })},
                {"normal_act", Json::array({{{"t", "acc"}, {"op", "3"}}})}
            }},
            {"conditions", {
                {"cost_over_5", {{"type", "cost"}, {"op", "over"}, {"value", 5.0}, {"timeout", 5000}}}
            }},
            {"states", {
                {"cast_skill", {
                    {"action", "use_ako"},
                    {"transitions", Json::array({{{"condition", "cost_over_5"}, {"next", "normal_next"}}})}
                }},
                {"normal_next", {{"action", "normal_act"}}}
            }}
        };

        auto ctx = std::make_unique<HeadlessTestActionContext>([]() { return 6.0; });
        auto* raw_ctx = ctx.get();
        int condition_frames = 0;
        AutoFight fight(
                std::move(ctx),
                AutoFight::HeadlessHooks{
                    .ensure_running = []() {},
                    .next_fight_frame = [&](cv::Mat& out) {
                        ++condition_frames;
                        out = cv::Mat(8, 8, CV_8UC3, cv::Scalar(0, 0, 0));
                        return condition_frames <= 6;
                    }
                },
                2
        );
        raw_ctx->bind(&fight);

        std::vector<std::unique_ptr<BaseDataUpdater>> updaters;
        updaters.push_back(std::make_unique<StubCostUpdater>(6.0));

        fight.init_workflow_from_model(parse_checked_workflow(doc), std::move(updaters));
        fight.snapshot().cost = 6.0;

        fight.run_state_transition_loop();

        require(fight.current_state_name() == "normal_next",
                "unset action_fail_transition fell through to normal condition transition");
        require(condition_frames >= 2, "evaluated normal condition loop across frames");
        require(raw_ctx->procedures.size() == 3 &&
                raw_ctx->procedures[0] == "fight_set_auto_on" &&
                raw_ctx->procedures[1] == "fight_set_auto_off" &&
                raw_ctx->procedures[2] == "fight_set_acc_phase_3",
                "auto skill ran postprocess fight_set_auto_off before fallthrough");
    }

    // Case C: C_decrease succeeds (cost drops 6.0 -> 2.5) + action_fail_transition IS set -> normal transition wins.
    {
        Json doc = {
            {"formation", {{"front", Json::array()}, {"all_appeared_skills", Json::array({"Ako"})}}},
            {"start_state", "cast_skill"},
            {"actions", {
                {"use_ako", Json::array({
                    {
                        {"t", "skill"},
                        {"op", "name"},
                        {"skill_n", "Ako"},
                        {"target", {{"op", "fixed"}, {"x", 500}, {"y", 300}}},
                        {"check", {{"op", "C_decrease"}, {"value", 3.0}, {"timeout", 1000}}}
                    }
                })},
                {"ok_act", Json::array({{{"t", "acc"}, {"op", "3"}}})},
                {"fail_act", Json::array({{{"t", "acc"}, {"op", "1"}}})}
            }},
            {"conditions", {
                {"cost_below_3", {{"type", "cost"}, {"op", "below"}, {"value", 3.0}, {"timeout", 5000}}}
            }},
            {"states", {
                {"cast_skill", {
                    {"action", "use_ako"},
                    {"transitions", Json::array({{{"condition", "cost_below_3"}, {"next", "success_state"}}})},
                    {"action_fail_transition", "recover_state"}
                }},
                {"success_state", {{"action", "ok_act"}}},
                {"recover_state", {{"action", "fail_act"}}}
            }}
        };

        auto ctx = std::make_unique<HeadlessTestActionContext>([]() { return 2.5; });
        auto* raw_ctx = ctx.get();
        AutoFight fight(
                std::move(ctx),
                AutoFight::HeadlessHooks{
                    .ensure_running = []() {},
                    .next_fight_frame = [](cv::Mat& out) {
                        out = cv::Mat(8, 8, CV_8UC3, cv::Scalar(0, 0, 0));
                        return true;
                    }
                },
                2
        );
        raw_ctx->bind(&fight);

        std::vector<std::unique_ptr<BaseDataUpdater>> updaters;
        updaters.push_back(std::make_unique<StubCostUpdater>(2.5));

        fight.init_workflow_from_model(parse_checked_workflow(doc), std::move(updaters));
        fight.snapshot().cost = 6.0;
        fight.snapshot().skill_last_detect[0].index = 0;

        fight.run_state_transition_loop();

        require(fight.current_state_name() == "success_state",
                "passing C_decrease check took normal transition instead of action_fail_transition");
        require(!raw_ctx->procedures.empty() && raw_ctx->procedures.back() == "fight_set_acc_phase_3",
                "executed success_state action");
    }
}

// 4. Verify Contract A NDJSON RuntimeEventSink sequence, transition_index, ordering, file stream, and run-failed.
void test_runtime_event_sink_contract_a()
{
    // Case A: Full graph traversing action-fail -> condition (index 1) -> default -> terminal run-completed.
    {
        Json doc = {
            {"formation", {{"front", Json::array()}, {"all_appeared_skills", Json::array({"Ako"})}}},
            {"start_state", "entry"},
            {"actions", {
                {"fail_skill", Json::array({
                    {
                        {"t", "skill"},
                        {"op", "name"},
                        {"skill_n", "Ako"},
                        {"target", {{"op", "fixed"}, {"x", 400}, {"y", 300}}},
                        {"check", {{"op", "C_decrease"}, {"value", 3.0}, {"timeout", 20}}}
                    }
                })},
                {"set_acc2", Json::array({{{"t", "acc"}, {"op", "2"}}})}
            }},
            {"conditions", {
                {"impossible_cost", {{"type", "cost"}, {"op", "over"}, {"value", 9.5}, {"timeout", 1}}},
                {"reachable_cost", {{"type", "cost"}, {"op", "over"}, {"value", 5.0}, {"timeout", 5000}}},
                {"timeout_cond", {{"type", "cost"}, {"op", "over"}, {"value", 9.9}, {"timeout", 1}}}
            }},
            {"states", {
                {"entry", {
                    {"action", "fail_skill"},
                    {"action_fail_transition", "branch_hub"}
                }},
                {"branch_hub", {
                    {"transitions", Json::array({
                        {{"condition", "impossible_cost"}, {"next", "wrong_state"}},
                        {{"condition", "reachable_cost"}, {"next", "fallback_hub"}}
                    })}
                }},
                {"fallback_hub", {
                    {"action", "set_acc2"},
                    {"transitions", Json::array({
                        {{"condition", "timeout_cond"}, {"next", "wrong_state"}}
                    })},
                    {"default_transition", "done_state"}
                }},
                {"done_state", Json::object()},
                {"wrong_state", Json::object()}
            }}
        };

        const auto temp_ndjson = std::filesystem::temp_directory_path() / "baas_contract_a_test.ndjson";
        std::filesystem::remove(temp_ndjson);

        std::vector<Json> seen;
        auto cb_sink = RuntimeEventSink::to_callback(
                [&](const Json& ev) { seen.push_back(ev); },
                "wf-hovercraft",
                "",
                "run-42"
        );

        auto ctx = std::make_unique<HeadlessTestActionContext>([]() { return 6.0; });
        auto* raw_ctx = ctx.get();
        AutoFight fight(
                std::move(ctx),
                AutoFight::HeadlessHooks{
                    .ensure_running = []() {},
                    .next_fight_frame = [](cv::Mat& out) {
                        out = cv::Mat(8, 8, CV_8UC3, cv::Scalar(0, 0, 0));
                        return true;
                    }
                },
                2
        );
        raw_ctx->bind(&fight);
        fight.set_event_sink(cb_sink);

        std::vector<std::unique_ptr<BaseDataUpdater>> updaters;
        updaters.push_back(std::make_unique<StubCostUpdater>(6.0));

        fight.init_workflow_from_model(parse_checked_workflow(doc), std::move(updaters));
        fight.snapshot().cost = 6.0;
        fight.snapshot().skill_last_detect[0].index = 0;

        fight.run_state_transition_loop();

        std::vector<std::string> kinds;
        for (std::size_t i = 0; i < seen.size(); ++i) {
            const auto& ev = seen[i];
            require(ev.at("protocol_version") == 1, "protocol_version == 1");
            require(ev.at("workflow_id") == "wf-hovercraft", "workflow_id preserved");
            require(ev.at("resource_identity") == workflow_resources().identity, "resource_identity populated");
            require(ev.at("run_id") == "run-42", "run_id preserved");
            require(ev.at("seq") == i + 1, "monotonic 1-based seq");
            require(ev.at("ts_ms").is_number_integer(), "ts_ms integer");
            kinds.push_back(ev.at("kind").get<std::string>());
        }

        const std::vector<std::string> expected_kinds = {
            "run-started",
            "action-started",
            "action-completed",
            "transition-selected",
            "state-entered",
            "transition-selected",
            "state-entered",
            "action-started",
            "action-completed",
            "transition-selected",
            "state-entered",
            "run-completed",
        };
        require(kinds == expected_kinds, "exact Contract A event kind ordering (transition-selected before state-entered)");

        require(seen[0].at("state_id") == "entry", "run-started state_id");
        require(seen[1].at("action_id") == "fail_skill", "action-started action_id");
        require(seen[2].at("success") == false, "failed skill reports success=false");

        require(seen[3].at("from") == "entry" && seen[3].at("to") == "branch_hub" &&
                seen[3].at("transition_kind") == "action-fail" && seen[3].at("transition_index").is_null(),
                "action-fail transition metadata");
        require(seen[4].at("state_id") == "branch_hub", "state-entered branch_hub");

        require(seen[5].at("from") == "branch_hub" && seen[5].at("to") == "fallback_hub" &&
                seen[5].at("transition_kind") == "condition" && seen[5].at("transition_index") == 1,
                "condition transition reports exact 0-based transition_index == 1");
        require(seen[6].at("state_id") == "fallback_hub", "state-entered fallback_hub");

        require(seen[8].at("action_id") == "set_acc2" && seen[8].at("success") == true,
                "set_acc2 reports success=true");
        require(seen[9].at("from") == "fallback_hub" && seen[9].at("to") == "done_state" &&
                seen[9].at("transition_kind") == "default" && seen[9].at("transition_index").is_null(),
                "default transition metadata");
        require(seen[11].at("state_id") == "done_state", "run-completed terminal state_id");

        // Verify NDJSON file sink flushes valid JSON lines and run-failed on stop signal.
        {
            auto file_sink = RuntimeEventSink::to_file(temp_ndjson, "wf-stop", "res-id", "run-stop");
            auto stop_ctx = std::make_unique<HeadlessTestActionContext>([]() { return 0.0; });
            auto* raw_stop_ctx = stop_ctx.get();
            AutoFight stop_fight(
                    std::move(stop_ctx),
                    AutoFight::HeadlessHooks{
                        .ensure_running = []() { throw HumanTakeOverError("Stop signaled"); },
                        .next_fight_frame = [](cv::Mat&) { return false; }
                    },
                    1
            );
            raw_stop_ctx->bind(&stop_fight);
            stop_fight.set_event_sink(file_sink);
            stop_fight.init_workflow_from_model(parse_checked_workflow({
                {"formation", {{"front", Json::array()}, {"all_appeared_skills", Json::array()}}},
                {"start_state", "entry"},
                {"actions", Json::object()},
                {"conditions", Json::object()},
                {"states", {{"entry", Json::object()}}}
            }), {});

            bool stopped = false;
            try {
                stop_fight.run_state_transition_loop();
            } catch (const HumanTakeOverError&) {
                stopped = true;
            }
            require(stopped, "stop signal propagated");
        }

        std::ifstream in(temp_ndjson);
        std::string line1, line2;
        require(static_cast<bool>(std::getline(in, line1)) && static_cast<bool>(std::getline(in, line2)),
                "NDJSON file contains 2 lines");
        const Json ev1 = Json::parse(line1);
        const Json ev2 = Json::parse(line2);
        require(ev1.at("kind") == "run-started" && ev2.at("kind") == "run-failed" &&
                ev2.at("state_id") == "entry" && ev2.at("message") == "Stop signaled",
                "NDJSON file recorded run-started and run-failed");
        in.close();
        std::filesystem::remove(temp_ndjson);

        // Verify host-initiated BAASRunCancelledError emits terminal run-cancelled instead of run-failed.
        {
            std::vector<Json> cancel_events;
            auto cancel_sink = RuntimeEventSink::to_callback(
                    [&](const Json& ev) { cancel_events.push_back(ev); },
                    "wf-cancel",
                    std::string(workflow_resource_identity()),
                    "run-cancel"
            );
            auto cancel_ctx = std::make_unique<HeadlessTestActionContext>([]() { return 0.0; });
            auto* raw_cancel_ctx = cancel_ctx.get();
            AutoFight cancel_fight(
                    std::move(cancel_ctx),
                    AutoFight::HeadlessHooks{
                        .ensure_running = []() { throw BAASRunCancelledError("host_shutdown"); },
                        .next_fight_frame = [](cv::Mat&) { return false; }
                    },
                    1
            );
            raw_cancel_ctx->bind(&cancel_fight);
            cancel_fight.set_event_sink(cancel_sink);
            cancel_fight.init_workflow_from_model(parse_checked_workflow({
                {"formation", {{"front", Json::array()}, {"all_appeared_skills", Json::array()}}},
                {"start_state", "entry"},
                {"actions", Json::object()},
                {"conditions", Json::object()},
                {"states", {{"entry", Json::object()}}}
            }), {});

            bool caught_cancelled = false;
            try {
                cancel_fight.run_state_transition_loop();
            } catch (const BAASRunCancelledError&) {
                caught_cancelled = true;
            }
            require(caught_cancelled, "BAASRunCancelledError propagated");
            require(cancel_events.size() == 2 &&
                    cancel_events[0].at("kind") == "run-started" &&
                    cancel_events[1].at("kind") == "run-cancelled" &&
                    cancel_events[1].at("state_id") == "entry" &&
                    cancel_events[1].at("reason") == "host_shutdown",
                    "BAASRunCancelledError recorded run-cancelled terminal event");
        }
    }
}

class StubBossHealthUpdater final : public BaseDataUpdater {
public:
    explicit StubBossHealthUpdater(long long current_hp)
        : BaseDataUpdater(),
          current_hp_(current_hp)
    {
    }

    UpdaterResult update(const UpdaterRoundRequest& req) override
    {
        ++calls;
        last_flags.store(req.boss_health_flags);
        return BossHealthUpdateResult{true, false, current_hp_, std::nullopt};
    }

    double estimated_time_cost(const UpdaterScheduleFlags&) const override
    {
        return 20.0;
    }

    std::string data_name() const override
    {
        return "StubBossHealth";
    }

    void display_data(const BattleSnapshot&) const override
    {
    }

    std::atomic<int> calls{0};
    std::atomic<std::uint8_t> last_flags{0};

private:
    long long current_hp_;
};

class StubBattleTimeUpdater final : public BaseDataUpdater {
public:
    explicit StubBattleTimeUpdater(int time_ms)
        : BaseDataUpdater(),
          time_ms_(time_ms)
    {
    }

    UpdaterResult update(const UpdaterRoundRequest&) override
    {
        ++calls;
        return BattleTimeUpdateResult{time_ms_};
    }

    double estimated_time_cost(const UpdaterScheduleFlags&) const override
    {
        return 30.0;
    }

    std::string data_name() const override
    {
        return "StubBattleTime";
    }

    void display_data(const BattleSnapshot&) const override
    {
    }

    std::atomic<int> calls{0};

private:
    int time_ms_;
};

// 5. Verify pending OR child and grandchild conditions schedule their data updaters.
void test_or_condition_schedules_child_updaters()
{
    // Direct OR child: parent Cost (> 9.0, stays pending) OR child BossHealth (<= 10000, matches).
    {
        Json doc = {
            {"formation", {{"front", Json::array()}, {"all_appeared_skills", Json::array({"Ako"})}}},
            {"start_state", "wait_or"},
            {"actions", Json::object()},
            {"conditions", {
                {"child_boss_low", {{"type", "boss_health"}, {"op", "C_below"}, {"value", 10000}, {"timeout", 5000}}},
                {"parent_cost", {
                    {"type", "cost"},
                    {"op", "over"},
                    {"value", 9.0},
                    {"timeout", 150},
                    {"or", Json::array({"child_boss_low"})}
                }}
            }},
            {"states", {
                {"wait_or", {
                    {"transitions", Json::array({
                        {{"condition", "parent_cost"}, {"next", "or_matched"}}
                    })},
                    {"default_transition", "timed_out_default"}
                }},
                {"or_matched", Json::object()},
                {"timed_out_default", Json::object()}
            }}
        };

        auto ctx = std::make_unique<HeadlessTestActionContext>([]() { return 5.0; });
        auto* raw_ctx = ctx.get();
        AutoFight fight(
                std::move(ctx),
                AutoFight::HeadlessHooks{
                    .ensure_running = []() {},
                    .next_fight_frame = [](cv::Mat& out) {
                        out = cv::Mat(8, 8, CV_8UC3, cv::Scalar(0, 0, 0));
                        return true;
                    }
                },
                2
        );
        raw_ctx->bind(&fight);

        auto stub_cost = std::make_unique<StubCostUpdater>(5.0);
        auto stub_boss = std::make_unique<StubBossHealthUpdater>(5000LL);
        auto* raw_boss = stub_boss.get();
        std::vector<std::unique_ptr<BaseDataUpdater>> updaters;
        updaters.push_back(std::move(stub_cost));
        updaters.push_back(std::move(stub_boss));

        fight.init_workflow_from_model(parse_checked_workflow(doc), std::move(updaters));
        fight.run_state_transition_loop();

        require(raw_boss->calls.load() >= 1,
                "pending OR child condition must schedule BossHealth updater");
        require((raw_boss->last_flags.load() & 0b010) != 0,
                "pending OR child condition must populate boss_health_flags");
        require(fight.current_state_name() == "or_matched",
                "transition must fire via OR child instead of timing out");
    }

    // Nested OR -> OR grandchild: Cost (> 9.0) OR (BossHealth (<= 1000) OR BattleTime (<= 01:00.000)).
    {
        Json doc = {
            {"formation", {{"front", Json::array()}, {"all_appeared_skills", Json::array({"Ako"})}}},
            {"start_state", "wait_nested_or"},
            {"actions", Json::object()},
            {"conditions", {
                {"leaf_time", {{"type", "battle_time"}, {"op", "below"}, {"value", 60000}, {"timeout", 5000}}},
                {"mid_boss", {
                    {"type", "boss_health"},
                    {"op", "C_below"},
                    {"value", 1000},
                    {"timeout", 5000},
                    {"or", Json::array({"leaf_time"})}
                }},
                {"root_cost", {
                    {"type", "cost"},
                    {"op", "over"},
                    {"value", 9.0},
                    {"timeout", 200},
                    {"or", Json::array({"mid_boss"})}
                }}
            }},
            {"states", {
                {"wait_nested_or", {
                    {"transitions", Json::array({
                        {{"condition", "root_cost"}, {"next", "grandchild_matched"}}
                    })},
                    {"default_transition", "timed_out_default"}
                }},
                {"grandchild_matched", Json::object()},
                {"timed_out_default", Json::object()}
            }}
        };

        auto ctx = std::make_unique<HeadlessTestActionContext>([]() { return 5.0; });
        auto* raw_ctx = ctx.get();
        AutoFight fight(
                std::move(ctx),
                AutoFight::HeadlessHooks{
                    .ensure_running = []() {},
                    .next_fight_frame = [](cv::Mat& out) {
                        out = cv::Mat(8, 8, CV_8UC3, cv::Scalar(0, 0, 0));
                        return true;
                    }
                },
                3
        );
        raw_ctx->bind(&fight);

        auto stub_cost = std::make_unique<StubCostUpdater>(5.0);
        auto stub_boss = std::make_unique<StubBossHealthUpdater>(50000LL);
        auto stub_time = std::make_unique<StubBattleTimeUpdater>(45000);
        auto* raw_time = stub_time.get();
        std::vector<std::unique_ptr<BaseDataUpdater>> updaters(8);
        updaters[0] = std::move(stub_cost);
        updaters[1] = std::move(stub_boss);
        updaters[7] = std::move(stub_time);

        fight.init_workflow_from_model(parse_checked_workflow(doc), std::move(updaters));
        fight.run_state_transition_loop();

        require(raw_time->calls.load() >= 1,
                "recursive OR traversal must schedule BattleTime grandchild updater");
        require(fight.current_state_name() == "grandchild_matched",
                "nested OR grandchild match must drive transition");
    }
}

// 6. Verify BattleUpdaterScheduler never deadlocks on non-std::exception or throwing error callbacks.
void test_scheduler_non_std_exception_and_error_callback_safety()
{
    struct NonStdToken {
        int code = 7;
    };

    BattleUpdaterScheduler scheduler(2);
    BattleSnapshot snapshot;
    snapshot.init_slots(3);
    std::atomic<int> error_count{0};

    auto req1 = std::make_shared<UpdaterRoundRequest>();
    req1->round_id = 1;
    const bool early = scheduler.run_round(
            {0, 1, 2},
            req1,
            [](std::uint8_t idx, const UpdaterRoundRequest&) -> UpdaterResult {
                if (idx == 0) {
                    throw NonStdToken{42};
                }
                if (idx == 1) {
                    throw std::runtime_error("simulated std::exception");
                }
                return CostUpdateResult{7.5};
            },
            [&](const CompletedUpdate& item) {
                apply_updater_result(snapshot, item.result);
                return false;
            },
            [&](std::uint8_t idx, const std::string&) {
                ++error_count;
                if (idx == 1) {
                    throw 99;
                }
            }
    );

    scheduler.drain_in_flight();
    require(!early, "round completes normally after throwing workers");
    require(error_count.load() == 2, "both std::exception and non-std::exception invoke on_error");
    require(snapshot.cost == 7.5, "sibling updater still delivers result after worker throws");
    require(!scheduler.is_in_flight(0) && !scheduler.is_in_flight(1) && !scheduler.is_in_flight(2),
            "in_flight_ flags cleared by RAII guard");

    // Early-stop round where an in-flight slow worker later throws a non-std::exception.
    SignalEvent slow_started;
    SignalEvent allow_throw;
    auto req2 = std::make_shared<UpdaterRoundRequest>();
    req2->round_id = 2;
    const bool early_stop = scheduler.run_round(
            {6, 0},
            req2,
            [&](std::uint8_t idx, const UpdaterRoundRequest&) -> UpdaterResult {
                if (idx == 6) {
                    slow_started.set();
                    allow_throw.wait();
                    throw NonStdToken{13};
                }
                slow_started.wait();
                return CostUpdateResult{9.25};
            },
            [&](const CompletedUpdate& item) {
                apply_updater_result(snapshot, item.result);
                return item.updater_idx == 0;
            }
    );
    require(early_stop, "0ms early-stop contract preserved");
    require(scheduler.is_in_flight(6), "slow worker still in flight at early return");
    allow_throw.set();
    scheduler.drain_in_flight();
    require(!scheduler.is_in_flight(6), "drain_in_flight completed after slow worker threw non-std::exception");
}

class MockOcrBackend final : public IOcrBackend {
public:
    void init_languages(const std::vector<std::string>&) override
    {
    }

    TextLine ocr_for_single_line(
            const std::string&,
            const cv::Mat&,
            const std::string&
    ) override
    {
        if (queue_.empty()) {
            return TextLine{};
        }
        TextLine next = std::move(queue_.front());
        queue_.erase(queue_.begin());
        return next;
    }

    OcrResult ocr(
            const std::string&,
            const cv::Mat&,
            const std::string&
    ) override
    {
        return OcrResult{};
    }

    void push(std::string text, std::vector<float> scores = {})
    {
        TextLine line;
        line.text = std::move(text);
        line.charScores = std::move(scores);
        queue_.push_back(std::move(line));
    }

private:
    std::vector<TextLine> queue_;
};

// 7. Verify BossHealthUpdater, SkillCostUpdater, and BattleTimeUpdater OCR parsing safety.
void test_ocr_updaters_malformed_and_fractional_safety()
{
    const ScreenshotFrame frame = ScreenshotFrame::from_unique_mat(
            cv::Mat(720, 1280, CV_8UC3, cv::Scalar(20, 20, 20))
    );

    // 7a. BossHealthUpdater
    {
        MockOcrBackend ocr;
        RecognitionConfig cfg;
        cfg.model = "digits";
        cfg.region = {10, 10, 110, 40};
        cfg.current_region = {10, 10, 60, 40};
        cfg.max_region = {60, 10, 110, 40};
        BossHealthUpdater updater(ocr, cfg);

        UpdaterRoundRequest req;
        req.frame = frame;

        // Current-only cases
        req.boss_health_flags = 0b010;
        const std::vector<std::pair<std::string, std::optional<long long>>> current_cases = {
            {"1234567", 1234567LL},
            {"", std::nullopt},
            {"12a34", std::nullopt},
            {"-500", std::nullopt},
            {"99999999999999999999999999", std::nullopt},
        };
        for (const auto& [text, expected] : current_cases) {
            ocr.push(text);
            const auto res = std::get<BossHealthUpdateResult>(updater.update(req));
            require(res.update_current && !res.update_max && res.current_health == expected,
                    "BossHealth current parse mismatch for: " + text);
        }

        // Max-only cases
        req.boss_health_flags = 0b001;
        ocr.push("9000000");
        require(std::get<BossHealthUpdateResult>(updater.update(req)).max_health == 9000000LL,
                "BossHealth max valid parse");
        ocr.push("99999999999999999999999999");
        require(!std::get<BossHealthUpdateResult>(updater.update(req)).max_health.has_value(),
                "BossHealth max overflow returns nullopt");

        // Combined cur/max cases
        req.boss_health_flags = 0b100;
        struct AllCase {
            std::string text;
            std::optional<long long> cur;
            std::optional<long long> max;
        };
        const std::vector<AllCase> all_cases = {
            {"500000/1000000", 500000LL, 1000000LL},
            {"/1000000", std::nullopt, 1000000LL},
            {"500000/", 500000LL, std::nullopt},
            {"500000/abc", 500000LL, std::nullopt},
            {"123/456/789", std::nullopt, std::nullopt},
            {"9999999999999999999999999/1000000", std::nullopt, 1000000LL},
            {"noslash", std::nullopt, std::nullopt},
        };
        for (const auto& tc : all_cases) {
            ocr.push(tc.text);
            const auto res = std::get<BossHealthUpdateResult>(updater.update(req));
            require(res.update_current && res.update_max &&
                    res.current_health == tc.cur && res.max_health == tc.max,
                    "BossHealth combined parse mismatch for: " + tc.text);
        }

        // Empty frame safety
        UpdaterRoundRequest empty_req;
        empty_req.boss_health_flags = 0b100;
        const auto empty_res = std::get<BossHealthUpdateResult>(updater.update(empty_req));
        require(!empty_res.current_health.has_value() && !empty_res.max_health.has_value(),
                "BossHealth empty frame returns nullopt");
    }

    // 7b. SkillCostUpdater
    {
        MockOcrBackend ocr;
        const std::vector<OcrRegion> regions = {
            {10, 10, 40, 40},
            {50, 10, 80, 40},
            {90, 10, 120, 40},
        };
        SkillCostUpdater updater(ocr, regions, "digits", 0.3f);

        UpdaterRoundRequest req;
        req.frame = frame;
        req.skill_cost_mask = 0b111;
        ocr.push("???", {0.9f, 0.9f, 0.9f});
        ocr.push("99999999999999999999");
        ocr.push("4", {0.95f});

        const auto res = std::get<SkillCostUpdateResult>(updater.update(req));
        require(res.slot_costs.size() == 3, "malformed/overflow OCR must not abort sibling slots");
        require(res.slot_costs[0].first == 0 && !res.slot_costs[0].second.has_value(),
                "noisy slot 0 returns nullopt");
        require(res.slot_costs[1].first == 1 && !res.slot_costs[1].second.has_value(),
                "overflow slot 1 returns nullopt");
        require(res.slot_costs[2].first == 2 && res.slot_costs[2].second == 4,
                "sibling slot 2 still parses cleanly");

        // Score threshold filtering & negative rejection
        req.skill_cost_mask = 0b011;
        ocr.push("12", {0.1f, 0.9f});
        ocr.push("-3", {0.9f, 0.9f});
        const auto filtered_res = std::get<SkillCostUpdateResult>(updater.update(req));
        require(filtered_res.slot_costs.size() == 2 &&
                filtered_res.slot_costs[0].second == 2 &&
                !filtered_res.slot_costs[1].second.has_value(),
                "SkillCost score filtering and negative rejection");

        // Empty frame safety
        UpdaterRoundRequest empty_req;
        empty_req.skill_cost_mask = 0b101;
        const auto empty_res = std::get<SkillCostUpdateResult>(updater.update(empty_req));
        require(empty_res.slot_costs.size() == 2 &&
                !empty_res.slot_costs[0].second.has_value() &&
                !empty_res.slot_costs[1].second.has_value(),
                "SkillCost empty frame returns nullopt for requested slots");
    }

    // 7c. BattleTimeUpdater (mm:ss.SSS and mm:ss)
    {
        MockOcrBackend ocr;
        RecognitionConfig cfg_ms;
        cfg_ms.model = "digits";
        cfg_ms.region = {10, 10, 120, 40};
        cfg_ms.time_format = 0;
        BattleTimeUpdater updater_ms(ocr, cfg_ms);

        UpdaterRoundRequest req;
        req.frame = frame;
        const std::vector<std::pair<std::string, std::optional<int>>> ms_cases = {
            {"01:01.5", 61500},
            {"01:01.05", 61050},
            {"01:01.50", 61500},
            {"01:01.005", 61005},
            {"02:30.123", 150123},
            {"00:00.0", 0},
            {":.", std::nullopt},
            {"01:01.", std::nullopt},
            {"01:.500", std::nullopt},
            {":01.500", std::nullopt},
            {"01:60.000", std::nullopt},
            {"01:01.1234", std::nullopt},
            {"999999999999:00.000", std::nullopt},
            {"40000:00.000", std::nullopt},
            {"01:02.3.4", std::nullopt},
            {"-1:00.000", std::nullopt},
        };
        for (const auto& [text, expected] : ms_cases) {
            ocr.push(text);
            const auto res = std::get<BattleTimeUpdateResult>(updater_ms.update(req));
            require(res.fight_left_time_ms == expected,
                    "BattleTime(mm:ss.SSS) mismatch for: " + text);
        }

        RecognitionConfig cfg_sec = cfg_ms;
        cfg_sec.time_format = 1;
        BattleTimeUpdater updater_sec(ocr, cfg_sec);
        const std::vector<std::pair<std::string, std::optional<int>>> sec_cases = {
            {"02:05", 125000},
            {"00:59", 59000},
            {"01:", std::nullopt},
            {":05", std::nullopt},
            {"01:65", std::nullopt},
            {"99999999999:00", std::nullopt},
            {"bad", std::nullopt},
        };
        for (const auto& [text, expected] : sec_cases) {
            ocr.push(text);
            const auto res = std::get<BattleTimeUpdateResult>(updater_sec.update(req));
            require(res.fight_left_time_ms == expected,
                    "BattleTime(mm:ss) mismatch for: " + text);
        }

        UpdaterRoundRequest empty_req;
        require(!std::get<BattleTimeUpdateResult>(updater_ms.update(empty_req)).fight_left_time_ms.has_value(),
                "BattleTime empty frame returns nullopt");
    }
}

std::filesystem::path find_repo_root(const char* argv0)
{
    std::vector<std::filesystem::path> starts;
    starts.push_back(std::filesystem::current_path());
    if (argv0 != nullptr && *argv0 != '\0') {
        std::error_code ec;
        const auto exe = std::filesystem::weakly_canonical(std::filesystem::path(argv0), ec);
        if (!ec && exe.has_parent_path()) {
            starts.push_back(exe.parent_path());
        }
    }
    for (const auto& base : starts) {
        std::filesystem::path cur = base;
        for (int depth = 0; depth < 8; ++depth) {
            if (std::filesystem::is_regular_file(cur / "apps" / "BAAS" / "resource" / "procedure" / "fight.json") &&
                std::filesystem::is_directory(cur / "apps" / "BAAS" / "resource" / "feature") &&
                std::filesystem::is_regular_file(cur / "resource" / "static.json")) {
                return cur;
            }
            if (!cur.has_parent_path() || cur.parent_path() == cur) {
                break;
            }
            cur = cur.parent_path();
        }
    }
    return {};
}

// 8. Verify fight.json fight_confirm_skip_animation and every referenced feature exist.
void test_fight_procedure_json_features_exist(const std::filesystem::path& repo_root)
{
    const auto feature_dir = repo_root / "apps" / "BAAS" / "resource" / "feature";
    std::set<std::string> defined_features;
    for (const auto& entry : std::filesystem::directory_iterator(feature_dir)) {
        if (!entry.is_regular_file() || entry.path().extension() != ".json") {
            continue;
        }
        std::ifstream ifs(entry.path());
        require(ifs.is_open(), "failed to open feature file: " + entry.path().string());
        const Json doc = Json::parse(ifs);
        for (const auto& [name, ignored] : doc.items()) {
            defined_features.insert(name);
        }
    }
    require(defined_features.contains("fight_pause-button_appear"),
            "fight_pause-button_appear must be defined in feature resources");

    const auto fight_proc_path = repo_root / "apps" / "BAAS" / "resource" / "procedure" / "fight.json";
    std::ifstream ifs(fight_proc_path);
    require(ifs.is_open(), "failed to open apps/BAAS/resource/procedure/fight.json");
    const Json proc_doc = Json::parse(ifs);
    require(proc_doc.contains("fight_confirm_skip_animation"),
            "fight.json must define fight_confirm_skip_animation");
    const auto& confirm_skip = proc_doc.at("fight_confirm_skip_animation");
    require(confirm_skip.at("ends") == "fight_pause-button_appear",
            "fight_confirm_skip_animation ends must be fight_pause-button_appear");

    for (const auto& [proc_name, proc_cfg] : proc_doc.items()) {
        if (proc_cfg.contains("ends")) {
            const auto& ends = proc_cfg.at("ends");
            if (ends.is_string()) {
                const std::string feat = ends.get<std::string>();
                require(defined_features.contains(feat),
                        proc_name + " end feature missing: " + feat);
            } else if (ends.is_array()) {
                for (const auto& item : ends) {
                    const std::string feat = item.get<std::string>();
                    require(defined_features.contains(feat),
                            proc_name + " end feature missing: " + feat);
                }
            }
        }
        if (proc_cfg.contains("possibles") && proc_cfg.at("possibles").is_array()) {
            for (const auto& entry : proc_cfg.at("possibles")) {
                const std::string feat = entry.at(0).get<std::string>();
                require(defined_features.contains(feat),
                        proc_name + " possible feature missing: " + feat);
            }
        }
    }
}

class RecordingSkillActionContext final : public BattleActionContext {
public:
    BattleCatalog catalog;
    BattleSnapshot state;
    std::vector<std::pair<std::string, std::optional<ProcedurePatch>>> calls;

    [[nodiscard]] const NameIndexMap& skill_name_indices() const noexcept override
    {
        return catalog.skill_name_to_index_map;
    }

    [[nodiscard]] const NameIndexMap& object_name_indices() const noexcept override
    {
        return catalog.obj_name_to_index_map;
    }

    [[nodiscard]] BattleSnapshot& snapshot() noexcept override
    {
        return state;
    }

    [[nodiscard]] const BattleSnapshot& snapshot() const noexcept override
    {
        return state;
    }

    void ensure_running() override
    {
    }

    void solve_procedure(const std::string& name, bool) override
    {
        calls.emplace_back(name, std::nullopt);
    }

    void solve_procedure(const std::string& name, ProcedureResult&, bool) override
    {
        calls.emplace_back(name, std::nullopt);
    }

    void solve_procedure(const std::string& name, const ProcedurePatch& patch, bool) override
    {
        calls.emplace_back(name, patch);
    }

    void update_cost_synchronously() override
    {
    }
};

// 9. Verify skill_handler partial/zero YOLO detection math and last_rel_skill_slot_idx history bounds.
void test_skill_handler_yolo_coordinate_math_and_history()
{
    RecordingSkillActionContext ctx;
    ctx.catalog.skill_name_to_index_map = {{"Ako", 0}, {"Himari", 1}, {"Mika", 2}};
    ctx.catalog.obj_name_to_index_map = {{"obj0", 0}, {"obj1", 1}, {"obj2", 2}};
    ctx.state.init_slots(3);
    ctx.state.skill_last_detect[0].index = 2;
    ctx.state.skill_last_detect[1].index = 1;
    ctx.state.skill_last_detect[2].index = 0;

    // 2 of 3 targets detected (obj1 is nullopt): mean must divide by 2, never 3.
    ctx.state.obj_last_appeared_pos[0] = DetectedObjectPosition{0, 0.9f, DetectedObjectBox{100, 200, 40, 60}};
    ctx.state.obj_last_appeared_pos[1] = std::nullopt;
    ctx.state.obj_last_appeared_pos[2] = DetectedObjectPosition{2, 0.8f, DetectedObjectBox{300, 400, 20, 80}};

    const std::vector<std::tuple<SkillTargetOp, int, int>> partial_cases = {
        {SkillTargetOp::YOLO_TOP_MEAN, 215, 300},
        {SkillTargetOp::YOLO_CENTER_MEAN, 215, 335},
        {SkillTargetOp::YOLO_GROUND_MEAN, 215, 370},
        {SkillTargetOp::YOLO_LEFT_MEAN, 200, 335},
        {SkillTargetOp::YOLO_RIGHT_MEAN, 230, 335},
    };

    for (const auto& [op, expected_x, expected_y] : partial_cases) {
        ctx.calls.clear();
        ActionStepConfig step;
        step.type = ActionType::SKILL;
        step.release_op = SkillReleaseOp::NAME;
        step.skill_id = "Ako";
        step.target_op = op;
        step.target_objects = {"obj0", "obj1", "obj2"};
        step.check_op = SkillCheckOp::NONE;

        skill_handler handler(ctx, step);
        require(handler.execute(), "partial YOLO skill release must succeed");
        require(ctx.calls.size() == 2 &&
                ctx.calls[1].first == "fight_release_skill_slot_2" &&
                ctx.calls[1].second.has_value() &&
                ctx.calls[1].second->override_first_possible_point.has_value(),
                "release procedure patch must record target point");
        const BAASPoint pt = *ctx.calls[1].second->override_first_possible_point;
        require(pt.x == expected_x && pt.y == expected_y,
                "YOLO mean target mismatch: got (" + std::to_string(pt.x) + "," + std::to_string(pt.y) + ")");
    }

    // Only 1 of 3 detected -> exact anchor without bias toward (0, 0).
    ctx.state.obj_last_appeared_pos[2] = std::nullopt;
    ctx.calls.clear();
    {
        ActionStepConfig step;
        step.type = ActionType::SKILL;
        step.release_op = SkillReleaseOp::NAME;
        step.skill_id = "Ako";
        step.target_op = SkillTargetOp::YOLO_CENTER_MEAN;
        step.target_objects = {"obj0", "obj1", "obj2"};
        step.check_op = SkillCheckOp::NONE;
        skill_handler handler(ctx, step);
        require(handler.execute(), "single detected YOLO target must succeed");
        const BAASPoint pt = *ctx.calls[1].second->override_first_possible_point;
        require(pt.x == 120 && pt.y == 230, "single detected target must not be biased toward (0,0)");
    }

    // Zero detected targets -> must throw RuntimeError and issue zero clicks.
    ctx.state.obj_last_appeared_pos[0] = std::nullopt;
    ctx.state.last_rel_skill_slot_idx.clear();
    ctx.calls.clear();
    {
        ActionStepConfig step;
        step.type = ActionType::SKILL;
        step.release_op = SkillReleaseOp::NAME;
        step.skill_id = "Ako";
        step.target_op = SkillTargetOp::YOLO_CENTER_MEAN;
        step.target_objects = {"obj0", "obj1", "obj2"};
        step.check_op = SkillCheckOp::NONE;
        skill_handler handler(ctx, step);
        bool threw = false;
        try {
            (void)handler.execute();
        } catch (const RuntimeError&) {
            threw = true;
        }
        require(threw, "zero detected YOLO targets must throw RuntimeError");
        require(ctx.calls.empty(), "zero detected YOLO targets must not invoke procedures");
        require(ctx.state.last_rel_skill_slot_idx.empty(),
                "zero detected YOLO targets must not mutate release history");
    }

    // History resize(3) fix: must not zero-fill when fewer than 3 skills have been released.
    ctx.state.last_rel_skill_slot_idx.clear();
    auto release_fixed = [&](const std::string& skill_name) {
        ActionStepConfig step;
        step.type = ActionType::SKILL;
        step.release_op = SkillReleaseOp::NAME;
        step.skill_id = skill_name;
        step.target_op = SkillTargetOp::FIXED;
        step.fixed_x = 640;
        step.fixed_y = 360;
        step.check_op = SkillCheckOp::NONE;
        skill_handler handler(ctx, step);
        require(handler.execute(), "fixed skill release must succeed");
    };

    release_fixed("Ako"); // slot 2
    require(ctx.state.last_rel_skill_slot_idx == std::vector<int>({2}),
            "1 release must keep history size == 1 (no zero-fill)");

    {
        ActionStepConfig bad_lr;
        bad_lr.type = ActionType::SKILL;
        bad_lr.release_op = SkillReleaseOp::LAST_RELEASE_POSITION;
        bad_lr.last_release_index = 1;
        bad_lr.target_op = SkillTargetOp::FIXED;
        bad_lr.fixed_x = 640;
        bad_lr.fixed_y = 360;
        bad_lr.check_op = SkillCheckOp::NONE;
        skill_handler handler(ctx, bad_lr);
        bool threw_oob = false;
        try {
            (void)handler.execute();
        } catch (const ValueError&) {
            threw_oob = true;
        }
        require(threw_oob, "l_rel_idx=1 after only 1 release must throw ValueError instead of returning phantom slot 0");
    }

    release_fixed("Himari"); // slot 1 -> {1, 2}
    require(ctx.state.last_rel_skill_slot_idx == std::vector<int>({1, 2}), "history after 2 releases");
    release_fixed("Mika"); // slot 0 -> {0, 1, 2}
    require(ctx.state.last_rel_skill_slot_idx == std::vector<int>({0, 1, 2}), "history after 3 releases");
    release_fixed("Ako"); // slot 2 -> {2, 0, 1}
    require(ctx.state.last_rel_skill_slot_idx == std::vector<int>({2, 0, 1}),
            "history caps cleanly at 3 most recent slots");
}

std::filesystem::path find_yolo_models_dir(const char* argv0)
{
    std::vector<std::filesystem::path> starts;
    starts.push_back(std::filesystem::current_path());
    if (argv0 != nullptr && *argv0 != '\0') {
        std::error_code ec;
        const auto exe = std::filesystem::weakly_canonical(std::filesystem::path(argv0), ec);
        if (!ec && exe.has_parent_path()) {
            starts.push_back(exe.parent_path());
        }
    }
    const std::vector<std::filesystem::path> rel_candidates = {
            std::filesystem::path("bin") / "resource" / "yolo_models",
            std::filesystem::path("baas-resources") / "resource" / "yolo_models",
            std::filesystem::path("resource") / "yolo_models",
    };
    for (const auto& base : starts) {
        std::filesystem::path cur = base;
        for (int depth = 0; depth < 8; ++depth) {
            for (const auto& rel : rel_candidates) {
                const auto candidate = cur / rel;
                if (std::filesystem::is_regular_file(candidate / "best.onnx") &&
                    std::filesystem::is_regular_file(candidate / "data.yaml")) {
                    return candidate;
                }
            }
            if (!cur.has_parent_path() || cur.parent_path() == cur) {
                break;
            }
            cur = cur.parent_path();
        }
    }
    return {};
}

// 10. Verify BAAS_Yolo_v8 statelessness, bounds safety, non-square scaling, and SkillNameUpdater cost sum.
void test_yolo_statelessness_and_skill_name_cost(
        const std::filesystem::path& repo_root,
        const char* argv0
)
{
    // Atomic init_model rollback on failure and stateless concurrent const preprocess_input_image_with_scale.
    {
        BAAS_Yolo_v8 uninited;
        yolo_d cfg;
        cfg.img_size = {320, 640};
        cfg.model_path = "nonexistent_non_square_yolo.onnx";
        bool threw = false;
        try {
            uninited.init_model(cfg, {"boss", "student"});
        } catch (const RuntimeError&) {
            threw = true;
        }
        require(threw, "missing model must throw RuntimeError");
        require(uninited.get_img_size() == std::pair<int, int>({640, 640}),
                "failed init_model must not mutate img_size");
        require(uninited.get_classes().empty(),
                "failed init_model must not mutate classes");

        const BAAS_Yolo_v8& const_yolo = uninited;
        cv::Mat wide_1280(720, 1280, CV_8UC3, cv::Scalar(10, 20, 30));
        cv::Mat canvas;
        const float scale = const_yolo.preprocess_input_image_with_scale(wide_1280, canvas);
        require(canvas.rows == 640 && canvas.cols == 640 && canvas.type() == CV_8UC3,
                "default letterbox must produce 640x640 RGB canvas");
        require(std::abs(scale - (1280.0f / 640.0f)) <= 1e-6f,
                "letterbox scale must pick max(In.cols/width, In.rows/height)");

        // Empty and invalid channel/depth inputs must throw ValueError.
        for (const cv::Mat& bad : {cv::Mat(), cv::Mat(16, 16, CV_8UC4), cv::Mat(16, 16, CV_32FC3)}) {
            bool rejected = false;
            try {
                cv::Mat out;
                (void)const_yolo.preprocess_input_image_with_scale(bad, out);
            } catch (const ValueError&) {
                rejected = true;
            }
            require(rejected, "invalid YOLO input Mat must throw ValueError");
        }

        // Concurrent const preprocess calls across 8 threads with distinct dimensions.
        std::atomic<bool> ok{true};
        std::vector<std::thread> workers;
        for (int t = 0; t < 8; ++t) {
            workers.emplace_back([&, t]() {
                const int rows = 200 + t * 80;
                const int cols = 400 + (7 - t) * 120;
                const cv::Mat img(rows, cols, t % 2 == 0 ? CV_8UC3 : CV_8UC1, cv::Scalar(40, 80, 120));
                const float expected_scale = (std::max)(
                        static_cast<float>(cols) / 640.0f,
                        static_cast<float>(rows) / 640.0f
                );
                for (int iter = 0; iter < 10; ++iter) {
                    cv::Mat out;
                    const float got_scale = const_yolo.preprocess_input_image_with_scale(img, out);
                    if (out.rows != 640 || out.cols != 640 || std::abs(got_scale - expected_scale) > 1e-6f) {
                        ok.store(false);
                    }
                }
            });
        }
        for (auto& w : workers) {
            w.join();
        }
        require(ok.load(), "concurrent const BAAS_Yolo_v8 preprocess must be stateless and deterministic");
    }

    // Verify packaged default_config.json preserves g2 YOLO defaults (6 threads, arena enabled).
    {
        const auto cfg_path = repo_root / "apps" / "BAAS" / "resource" / "config" / "default_config.json";
        std::ifstream ifs(cfg_path);
        require(ifs.is_open(), "failed to open apps/BAAS/resource/config/default_config.json");
        const Json cfg_doc = Json::parse(ifs);
        const auto& yolo_cfg = cfg_doc.at("auto_fight").at("yolo");
        require(yolo_cfg.at("num_thread").get<int>() == 6,
                "default_config.json auto_fight.yolo.num_thread must be 6");
        require(yolo_cfg.at("enable_cpu_memory_arena").get<bool>() == true,
                "default_config.json auto_fight.yolo.enable_cpu_memory_arena must be true");
    }

    // Vectorized fill_yolo_blob & decode_yolo_output bounds validation.
    {
        std::vector<float> fp32;
        std::vector<Ort::Float16_t> fp16;
        cv::Mat bgr(16, 20, CV_8UC3, cv::Scalar(51, 102, 204));
        fill_yolo_blob(bgr, fp32);
        fill_yolo_blob(bgr, fp16);
        require(fp32.size() == 3 * bgr.total() && fp16.size() == fp32.size(), "fill_yolo_blob sizes");

        bool empty_blob_rejected = false;
        try {
            fill_yolo_blob(cv::Mat(), fp32);
        } catch (const ValueError&) {
            empty_blob_rejected = true;
        }
        require(empty_blob_rejected, "fill_yolo_blob rejects empty Mat");

        cv::Mat rows(6, 4, CV_32F, cv::Scalar(0.0f));
        rows.at<float>(0, 0) = 50.0f;
        rows.at<float>(1, 0) = 60.0f;
        rows.at<float>(2, 0) = 20.0f;
        rows.at<float>(3, 0) = 10.0f;
        rows.at<float>(4, 0) = 0.85f;
        std::vector<yolo_single_res> dets;
        decode_yolo_output(rows, 2, 2.0f, 0.5f, 0.5f, GROUP_NMS, dets);
        require(dets.size() == 1 && dets[0].class_id == 0 && dets[0].box == cv::Rect(80, 110, 40, 20),
                "decode_yolo_output decodes valid FP32 row tensor");

        bool mismatch_rejected = false;
        try {
            decode_yolo_output(rows, 3, 2.0f, 0.5f, 0.5f, GROUP_NMS, dets);
        } catch (const ValueError&) {
            mismatch_rejected = true;
        }
        require(mismatch_rejected, "decode_yolo_output rejects class_count mismatch");

        bool bad_scale_rejected = false;
        try {
            decode_yolo_output(rows, 2, 0.0f, 0.5f, 0.5f, GROUP_NMS, dets);
        } catch (const ValueError&) {
            bad_scale_rejected = true;
        }
        require(bad_scale_rejected, "decode_yolo_output rejects non-positive scale");

        // Adversarial non-finite (+Inf/NaN), huge overflow, and negative-dimension boxes must be rejected.
        {
            const float qnan = std::numeric_limits<float>::quiet_NaN();
            const float pinf = std::numeric_limits<float>::infinity();
            cv::Mat adv(6, 7, CV_32F, cv::Scalar(0.0f));
            // Col 0: +Inf score on class 0, finite 0.85 on class 1 -> class 1 wins cleanly.
            adv.at<float>(0, 0) = 100.0f;
            adv.at<float>(1, 0) = 100.0f;
            adv.at<float>(2, 0) = 40.0f;
            adv.at<float>(3, 0) = 40.0f;
            adv.at<float>(4, 0) = pinf;
            adv.at<float>(5, 0) = 0.85f;
            // Col 1: +Inf score only -> must be skipped completely.
            adv.at<float>(0, 1) = 100.0f;
            adv.at<float>(1, 1) = 100.0f;
            adv.at<float>(2, 1) = 40.0f;
            adv.at<float>(3, 1) = 40.0f;
            adv.at<float>(4, 1) = pinf;
            // Col 2: NaN coord -> skipped.
            adv.at<float>(0, 2) = qnan;
            adv.at<float>(1, 2) = 100.0f;
            adv.at<float>(2, 2) = 40.0f;
            adv.at<float>(3, 2) = 40.0f;
            adv.at<float>(4, 2) = 0.92f;
            // Col 3: +Inf coord -> skipped.
            adv.at<float>(0, 3) = pinf;
            adv.at<float>(1, 3) = 100.0f;
            adv.at<float>(2, 3) = 40.0f;
            adv.at<float>(3, 3) = 40.0f;
            adv.at<float>(4, 3) = 0.93f;
            // Col 4: 1e30f huge coord -> skipped (no INT_MIN UB).
            adv.at<float>(0, 4) = 1e30f;
            adv.at<float>(1, 4) = 100.0f;
            adv.at<float>(2, 4) = 40.0f;
            adv.at<float>(3, 4) = 40.0f;
            adv.at<float>(4, 4) = 0.94f;
            // Col 5: negative width/height -> skipped.
            adv.at<float>(0, 5) = 100.0f;
            adv.at<float>(1, 5) = 100.0f;
            adv.at<float>(2, 5) = -40.0f;
            adv.at<float>(3, 5) = -40.0f;
            adv.at<float>(4, 5) = 0.95f;
            // Col 6: zero width -> skipped.
            adv.at<float>(0, 6) = 100.0f;
            adv.at<float>(1, 6) = 100.0f;
            adv.at<float>(2, 6) = 0.0f;
            adv.at<float>(3, 6) = 40.0f;
            adv.at<float>(4, 6) = 0.96f;

            for (const NMS_option mode : {NO_NMS, GROUP_NMS, WHOLE_NMS}) {
                std::vector<yolo_single_res> adv_out;
                decode_yolo_output(adv, 2, 1.0f, 0.5f, 0.5f, mode, adv_out);
                require(adv_out.size() == 1 && adv_out[0].class_id == 1 &&
                        std::abs(adv_out[0].confidence - 0.85f) <= 1e-6f &&
                        adv_out[0].box == cv::Rect(80, 80, 40, 40),
                        "decode_yolo_output must reject +Inf/NaN/overflow/non-positive proposals");
            }

            // Huge scale pushing valid coords over int32 bounds must skip cleanly without UB.
            std::vector<yolo_single_res> scaled_out;
            decode_yolo_output(rows, 2, 1e30f, 0.5f, 0.5f, GROUP_NMS, scaled_out);
            require(scaled_out.empty(), "decode_yolo_output must skip proposals overflowing int bounds under huge scale");
        }

        // Stage 4 SIMD equivalence: fill_yolo_blob (FP32 & FP16), preprocess_input_image_with_scale,
        // and decode_yolo_output (flat-bucket GROUP_NMS / WHOLE_NMS / NO_NMS + CV_16F + ties).
        {
            cv::RNG rng(20261229);
            for (const cv::Size sz : {cv::Size(1, 1), cv::Size(3, 5), cv::Size(7, 4),
                                      cv::Size(15, 3), cv::Size(17, 6), cv::Size(33, 5),
                                      cv::Size(64, 48)}) {
                cv::Mat storage(sz.height + 2, sz.width + 9, CV_8UC3);
                rng.fill(storage, cv::RNG::UNIFORM, 0, 256);
                const cv::Mat noncontig = storage(cv::Rect(2, 1, sz.width, sz.height));
                const cv::Mat contig = noncontig.clone();

                for (const cv::Mat& rgb : {noncontig, contig}) {
                    std::vector<float> got_f32;
                    std::vector<Ort::Float16_t> got_f16;
                    fill_yolo_blob(rgb, got_f32);
                    fill_yolo_blob(rgb, got_f16);

                    std::array<cv::Mat, 3> ref_planes;
                    cv::split(rgb, ref_planes.data());
                    std::vector<float> ref_f32(3 * rgb.total());
                    std::vector<Ort::Float16_t> ref_f16(3 * rgb.total());
                    for (std::size_t ch = 0; ch < 3; ++ch) {
                        cv::Mat d32(rgb.size(), CV_32F, ref_f32.data() + ch * rgb.total());
                        cv::Mat d16(rgb.size(), CV_16F, ref_f16.data() + ch * rgb.total());
                        ref_planes[ch].convertTo(d32, CV_32F, 1.0 / 255.0);
                        ref_planes[ch].convertTo(d16, CV_16F, 1.0 / 255.0);
                    }
                    for (std::size_t i = 0; i < ref_f32.size(); ++i) {
                        require(std::abs(got_f32[i] - ref_f32[i]) <= 1e-6f,
                                "SIMD fill_yolo_blob FP32 must match OpenCV split+convertTo");
                        require(got_f16[i].val == ref_f16[i].val,
                                "SIMD fill_yolo_blob FP16 must be bit-exact vs OpenCV split+convertTo");
                    }
                }
            }

            // Letterbox padding-strip equivalence across square, wide, tall, tiny, and grayscale frames.
            BAAS_Yolo_v8 lb_yolo;
            const std::vector<cv::Mat> lb_inputs = {
                    cv::Mat(640, 640, CV_8UC3, cv::Scalar(12, 34, 56)),
                    cv::Mat(720, 1280, CV_8UC3, cv::Scalar(78, 90, 112)),
                    cv::Mat(1280, 720, CV_8UC3, cv::Scalar(200, 100, 50)),
                    cv::Mat(3, 7, CV_8UC3, cv::Scalar(15, 25, 35)),
                    cv::Mat(1, 1, CV_8UC1, cv::Scalar(180))
            };
            cv::Mat reused_out;
            for (const cv::Mat& inp : lb_inputs) {
                const float sc = lb_yolo.preprocess_input_image_with_scale(inp, reused_out);
                const float x_sc = static_cast<float>(inp.cols) / 640.0f;
                const float y_sc = static_cast<float>(inp.rows) / 640.0f;
                const float exp_sc = (std::max)(x_sc, y_sc);
                const int exp_cols = x_sc >= y_sc ? 640 : std::clamp(static_cast<int>(static_cast<float>(inp.cols) / exp_sc), 1, 640);
                const int exp_rows = y_sc >= x_sc ? 640 : std::clamp(static_cast<int>(static_cast<float>(inp.rows) / exp_sc), 1, 640);
                cv::Mat resized;
                cv::resize(inp, resized, cv::Size(exp_cols, exp_rows));
                cv::Mat ref_canvas = cv::Mat::zeros(640, 640, CV_8UC3);
                cv::cvtColor(resized, ref_canvas(cv::Rect(0, 0, exp_cols, exp_rows)),
                             inp.channels() == 3 ? cv::COLOR_BGR2RGB : cv::COLOR_GRAY2RGB);
                require(std::abs(sc - exp_sc) <= 1e-6f &&
                        cv::norm(reused_out, ref_canvas, cv::NORM_INF) == 0.0,
                        "padding-strip letterbox must be bit-exact across square/wide/tall/tiny/gray frames");
            }

            // Multi-class dense decode_yolo_output equivalence (ascending class order + ties + FP16).
            constexpr int kClasses = 8;
            constexpr int kCols = 73; // odd width exercising SIMD + scalar tail
            cv::Mat dense(4 + kClasses, kCols, CV_32F, cv::Scalar(0.1f));
            for (int col = 0; col < kCols; ++col) {
                dense.at<float>(0, col) = 50.0f + static_cast<float>((col % 9) * 40);
                dense.at<float>(1, col) = 60.0f + static_cast<float>((col / 9) * 35);
                dense.at<float>(2, col) = 36.0f;
                dense.at<float>(3, col) = 28.0f;
                if (col % 2 == 0) {
                    const int cls = (kClasses - 1) - ((col / 2) % kClasses);
                    dense.at<float>(4 + cls, col) = 0.65f + 0.01f * static_cast<float>(col % 17);
                    // Tie on a later class must lose to earlier class index.
                    if (cls + 1 < kClasses && col % 6 == 0) {
                        dense.at<float>(4 + cls + 1, col) = dense.at<float>(4 + cls, col);
                    }
                }
            }
            // Inject NaN/+Inf/-Inf on non-winning classes and one pure-Inf column.
            dense.at<float>(4 + 0, 2) = std::numeric_limits<float>::infinity();
            dense.at<float>(4 + 1, 4) = std::numeric_limits<float>::quiet_NaN();
            dense.at<float>(4 + 2, 6) = -std::numeric_limits<float>::infinity();

            std::vector<yolo_single_res> group_res;
            decode_yolo_output(dense, kClasses, 1.5f, 0.5f, 0.45f, GROUP_NMS, group_res);
            require(!group_res.empty(), "dense multi-class GROUP_NMS must produce detections");
            for (std::size_t i = 1; i < group_res.size(); ++i) {
                require(group_res[i - 1].class_id <= group_res[i].class_id,
                        "GROUP_NMS must preserve ascending class_id order matching std::map");
            }

            cv::Mat dense_f16;
            dense.convertTo(dense_f16, CV_16F);
            std::vector<yolo_single_res> group_res_f16;
            decode_yolo_output(dense_f16, kClasses, 1.5f, 0.5f, 0.45f, GROUP_NMS, group_res_f16);
            require(group_res_f16.size() == group_res.size(), "CV_16F decode_yolo_output parity");
        }
    }

    // SkillNameUpdater::estimated_time_cost tmp_cnt += regression check + Stage 4 SIMD matching & edge cases.
    {
        baas::init_path(repo_root);
        baas::static_config = BAASStaticConfig::getStaticConfig();

        BattleCatalog catalog;
        catalog.slot_count = 3;
        skill_template s0;
        s0.name = "SkillA";
        s0.skill_active_templates.push_back(template_info{cv::Mat(10, 10, CV_8UC3, cv::Scalar(0, 0, 0)), {0, 0, 0}, {}});
        skill_template s1;
        s1.name = "SkillB";
        s1.skill_active_templates.push_back(template_info{cv::Mat(10, 10, CV_8UC3, cv::Scalar(0, 0, 0)), {0, 0, 0}, {}});
        s1.skill_inactive_templates.push_back(template_info{cv::Mat(10, 10, CV_8UC3, cv::Scalar(0, 0, 0)), {0, 0, 0}, {}});
        catalog.all_possible_skills.push_back(std::move(s0));
        catalog.all_possible_skills.push_back(std::move(s1));

        SkillNameUpdater updater(catalog);
        UpdaterScheduleFlags flags;
        flags.reset_for_round(3);
        flags.each_slot_possible_templates[0] = {0, 1, -1, 99};

        const double c0 = catalog.all_possible_skills[0].skill_active_templates[0].estimated_match_template_time_cost[0];
        const double c1a = catalog.all_possible_skills[1].skill_active_templates[0].estimated_match_template_time_cost[0];
        const double c1i = catalog.all_possible_skills[1].skill_inactive_templates[0].estimated_match_template_time_cost[0];
        // Total templates across skill 0 (1) and skill 1 (2) is tmp_cnt = 3.
        const double expected_cost = c0 * (3.0 - 0.0) / 3.0 + (c1a + c1i) * (3.0 - 1.0) / 3.0;
        const double actual_cost = updater.estimated_time_cost(flags);
        require(std::abs(actual_cost - expected_cost) <= 1e-6 * (1.0 + std::abs(expected_cost)),
                "SkillNameUpdater::estimated_time_cost must accumulate tmp_cnt across all skills in slot");

        // Stage 4 SkillNameUpdater equivalence, empty/missing template safety, and odd/OOB frame dimensions.
        const auto slot_regions = baas::static_config->get<std::vector<BAASRectangle>>(
                "/BAAS/auto_fight/Skill/slot/match_template_regions"
        );
        cv::RNG rng(20261230);
        auto make_textured = [&](int w, int h, int seed_bias, bool desaturated) {
            cv::Mat img(h, w, CV_8UC3);
            for (int y = 0; y < h; ++y) {
                for (int x = 0; x < w; ++x) {
                    const int v = (x * 7 + y * 11 + seed_bias * 37) % 180 + 30;
                    if (desaturated) {
                        const unsigned char g = static_cast<unsigned char>(v);
                        img.at<cv::Vec3b>(y, x) = cv::Vec3b(g, g, g);
                    } else {
                        img.at<cv::Vec3b>(y, x) = cv::Vec3b(
                                static_cast<unsigned char>((v + seed_bias * 19) % 240),
                                static_cast<unsigned char>((v * 2 + 40) % 240),
                                static_cast<unsigned char>((255 - v) % 240)
                        );
                    }
                }
            }
            return img;
        };

        BattleCatalog rich_cat;
        rich_cat.slot_count = 3;
        // Skill 0: standard 80x61 active + 41x61 inactive (uses 0.5x coarse -> 1.0x fine -> BGR verify).
        skill_template rs0;
        rs0.name = "Rich0";
        const cv::Mat act0 = make_textured(80, 61, 1, false);
        const cv::Mat inact0 = make_textured(41, 61, 2, true);
        rs0.skill_active_templates.push_back(template_info{act0, BAASImageUtil::get_mean_rgb(act0), {}});
        rs0.skill_inactive_templates.push_back(template_info{inact0, BAASImageUtil::get_mean_rgb(inact0), {}});
        // Skill 1: tiny 12x12 active (<16px -> direct 1.0x SIMD path) + empty & oversized templates.
        skill_template rs1;
        rs1.name = "Rich1";
        const cv::Mat act1 = make_textured(12, 12, 3, false);
        rs1.skill_active_templates.push_back(template_info{cv::Mat(), {0, 0, 0}, {}});
        rs1.skill_active_templates.push_back(template_info{cv::Mat(200, 200, CV_8UC3, cv::Scalar(10, 20, 30)), {30, 20, 10}, {}});
        rs1.skill_active_templates.push_back(template_info{act1, BAASImageUtil::get_mean_rgb(act1), {}});
        // Skill 2: flat zero-variance template (must never false-positive).
        skill_template rs2;
        rs2.name = "Rich2";
        rs2.skill_active_templates.push_back(template_info{cv::Mat(40, 40, CV_8UC3, cv::Scalar(100, 100, 100)), {100, 100, 100}, {}});
        rich_cat.all_possible_skills.push_back(std::move(rs0));
        rich_cat.all_possible_skills.push_back(std::move(rs1));
        rich_cat.all_possible_skills.push_back(std::move(rs2));

        SkillNameUpdater rich_updater(rich_cat);

        // Compose 1280x720 frame: slot 0 has Skill 0 active at odd offset (5, 7), slot 1 has Skill 1 tiny active, slot 2 has miss.
        cv::Mat frame(720, 1280, CV_8UC3);
        rng.fill(frame, cv::RNG::UNIFORM, 10, 120);
        act0.copyTo(frame(cv::Rect(slot_regions[0].ul.x + 5, slot_regions[0].ul.y + 7, act0.cols, act0.rows)));
        act1.copyTo(frame(cv::Rect(slot_regions[1].ul.x + 15, slot_regions[1].ul.y + 11, act1.cols, act1.rows)));

        UpdaterRoundRequest req;
        req.round_id = 1;
        req.frame = ScreenshotFrame::from_mat(frame);
        req.prior_skills.assign(3, slot_skill{});
        req.each_slot_possible_templates = {{2, 1, 0}, {0, 1, 2}, {0, 1, 2}};
        const auto res = std::get<SkillNameUpdateResult>(rich_updater.update(req));
        require(res.entries.size() == 2 &&
                res.entries[0].slot_idx == 0 && res.entries[0].skill_idx == 0 && res.entries[0].is_active &&
                res.entries[1].slot_idx == 1 && res.entries[1].skill_idx == 1 && res.entries[1].is_active,
                "SkillNameUpdater must match 80x61 + tiny 12x12 templates while rejecting empty/oversized/flat");

        // Non-1280x720 1920x1080 frame scaling must also match Skill 0 active cleanly.
        cv::Mat frame_1080;
        cv::resize(frame, frame_1080, cv::Size(1920, 1080), 0.0, 0.0, cv::INTER_LINEAR);
        req.frame = ScreenshotFrame::from_mat(frame_1080);
        const auto res_1080 = std::get<SkillNameUpdateResult>(rich_updater.update(req));
        require(!res_1080.entries.empty() && res_1080.entries[0].slot_idx == 0 &&
                res_1080.entries[0].skill_idx == 0 && res_1080.entries[0].is_active,
                "SkillNameUpdater must match on scaled 1920x1080 frames via canonical_1280");

        // Odd/OOB frame dimensions (1280x400 where y=670 is OOB, tiny 16x16, grayscale) must return empty cleanly without throwing.
        for (const cv::Mat& odd_frame : {
                     cv::Mat(400, 1280, CV_8UC3, cv::Scalar(50, 60, 70)),
                     cv::Mat(16, 16, CV_8UC3, cv::Scalar(50, 60, 70)),
                     cv::Mat(720, 1280, CV_8UC1, cv::Scalar(80))
             }) {
            req.frame = ScreenshotFrame::from_mat(odd_frame);
            const auto odd_res = std::get<SkillNameUpdateResult>(rich_updater.update(req));
            require(odd_res.entries.empty(), "SkillNameUpdater must safely ignore odd/OOB/type-mismatched frames");
        }
    }

    // Real ONNX model class-count validation and concurrent const run_session() test (when model is available).
    const std::filesystem::path yolo_dir = find_yolo_models_dir(argv0);
    if (!yolo_dir.empty()) {
        {
            BAAS_Yolo_v8 mismatched;
            yolo_d cfg;
            cfg.model_path = yolo_dir / "best.onnx";
            cfg.num_thread = 2;
            bool rejected = false;
            try {
                mismatched.init_model(cfg, {"wrong_single_class"});
            } catch (const RuntimeError&) {
                rejected = true;
            }
            require(rejected, "real YOLO model must reject mismatched class list during init_model");
        }

        BAAS_Yolo_v8 detector;
        yolo_d cfg;
        cfg.model_path = yolo_dir / "best.onnx";
        cfg.yaml_path = yolo_dir / "data.yaml";
        cfg.num_thread = 2;
        detector.init_model(cfg);

        const BAAS_Yolo_v8& const_detector = detector;
        const_detector.warm_up();

        const cv::Mat frame_a(720, 1280, CV_8UC3, cv::Scalar(32, 64, 96));
        const cv::Mat frame_b(480, 640, CV_8UC3, cv::Scalar(120, 40, 20));
        yolo_res ref_a;
        yolo_res ref_b;
        const_detector.run_session(frame_a, ref_a, GROUP_NMS);
        const_detector.run_session(frame_b, ref_b, GROUP_NMS);

        std::atomic<bool> ok{true};
        std::vector<std::thread> workers;
        for (int t = 0; t < 4; ++t) {
            workers.emplace_back([&, t]() {
                const cv::Mat& input = (t % 2 == 0) ? frame_a : frame_b;
                const yolo_res& expected = (t % 2 == 0) ? ref_a : ref_b;
                for (int iter = 0; iter < 3; ++iter) {
                    yolo_res actual;
                    const_detector.run_session(input, actual, GROUP_NMS);
                    if (actual.results.size() != expected.results.size()) {
                        ok.store(false);
                        return;
                    }
                    for (std::size_t i = 0; i < actual.results.size(); ++i) {
                        if (actual.results[i].class_id != expected.results[i].class_id ||
                            actual.results[i].box != expected.results[i].box ||
                            std::abs(actual.results[i].confidence - expected.results[i].confidence) > 1e-5f) {
                            ok.store(false);
                            return;
                        }
                    }
                }
            });
        }
        for (auto& w : workers) {
            w.join();
        }
        require(ok.load(), "concurrent const BAAS_Yolo_v8::run_session must be stateless and deterministic");

        // Atomic re-init check: failed re-init must preserve loaded session, classes, and img_size intact.
        {
            const auto orig_classes = detector.get_classes();
            const auto orig_img_size = detector.get_img_size();
            yolo_d bad_reinit = cfg;
            bad_reinit.model_path = yolo_dir / "nonexistent_reinit.onnx";
            bad_reinit.img_size = {320, 320};
            bool threw_reinit = false;
            try {
                detector.init_model(bad_reinit, {"bogus_class"});
            } catch (const RuntimeError&) {
                threw_reinit = true;
            }
            require(threw_reinit, "failed re-init must throw RuntimeError");
            require(detector.get_classes() == orig_classes && detector.get_img_size() == orig_img_size,
                    "failed re-init must not leave split-brain metadata");
            yolo_res post_fail;
            const_detector.run_session(frame_a, post_fail, GROUP_NMS);
            require(post_fail.results.size() == ref_a.results.size(),
                    "failed re-init must keep prior loaded session runnable");

            // FP16 model file loaded as FP32 YOLO_DETECT_V8 must be rejected during init_model via dtype check.
            if (std::filesystem::is_regular_file(yolo_dir / "best_fp16.onnx")) {
                BAAS_Yolo_v8 dtype_mismatch;
                yolo_d fp16_as_fp32 = cfg;
                fp16_as_fp32.model_path = yolo_dir / "best_fp16.onnx";
                fp16_as_fp32.modelType = YOLO_DETECT_V8;
                bool threw_dtype = false;
                try {
                    dtype_mismatch.init_model(fp16_as_fp32);
                } catch (const RuntimeError&) {
                    threw_dtype = true;
                }
                require(threw_dtype, "FP16 ONNX model loaded as YOLO_DETECT_V8 must fail in init_model");
            }
        }
        std::cout << "Real YOLO ONNX concurrent stateless inference check PASSED.\n";
    }
}

// 11. Verify AutoFight consumes narrow BattleSessionContext directly (zero BAAS/HeadlessHooks)
//     and drains in-flight updaters at state-transition boundaries before next state begins.
void test_battle_session_context_and_state_transition_drain()
{
    class SlowBossUpdater final : public BaseDataUpdater {
    public:
        SlowBossUpdater(
                SignalEvent& started,
                std::atomic<bool>& in_flight,
                std::atomic<bool>& finished
        )
            : started_(started),
              in_flight_(in_flight),
              finished_(finished)
        {
        }

        UpdaterResult update(const UpdaterRoundRequest&) override
        {
            in_flight_.store(true, std::memory_order_release);
            started_.set();
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            finished_.store(true, std::memory_order_release);
            in_flight_.store(false, std::memory_order_release);
            return BossHealthUpdateResult{true, false, 999999LL, std::nullopt};
        }

        double estimated_time_cost(const UpdaterScheduleFlags&) const override
        {
            return 10.0;
        }

        std::string data_name() const override
        {
            return "SlowBoss";
        }

        void display_data(const BattleSnapshot&) const override
        {
        }

    private:
        SignalEvent& started_;
        std::atomic<bool>& in_flight_;
        std::atomic<bool>& finished_;
    };

    class FastCostAfterSlowStartUpdater final : public BaseDataUpdater {
    public:
        explicit FastCostAfterSlowStartUpdater(SignalEvent& slow_started)
            : slow_started_(slow_started)
        {
        }

        UpdaterResult update(const UpdaterRoundRequest&) override
        {
            slow_started_.wait();
            return CostUpdateResult{8.0};
        }

        double estimated_time_cost(const UpdaterScheduleFlags&) const override
        {
            return 20.0;
        }

        std::string data_name() const override
        {
            return "FastCost";
        }

        void display_data(const BattleSnapshot&) const override
        {
        }

    private:
        SignalEvent& slow_started_;
    };

    class CustomBattleSession final : public BattleSessionContext {
    public:
        CustomBattleSession(
                std::atomic<bool>& slow_in_flight,
                std::atomic<bool>& slow_finished,
                std::atomic<bool>& observed_clean_drain,
                std::vector<std::string>& procedures
        )
            : slow_in_flight_(slow_in_flight),
              slow_finished_(slow_finished),
              observed_clean_drain_(observed_clean_drain),
              procedures_(procedures)
        {
        }

        void ensure_running() override
        {
            ++ensure_running_calls_;
        }

        [[nodiscard]] int max_updater_threads() const noexcept override
        {
            return 2;
        }

        [[nodiscard]] std::string server() const override
        {
            return "CN";
        }

        [[nodiscard]] std::string language() const override
        {
            return "zh-cn";
        }

        [[nodiscard]] std::string image_resource_prefix() const override
        {
            return "CN.zh-cn.";
        }

        bool next_fight_frame(ScreenshotFrame& out_frame) override
        {
            ++frames_delivered_;
            out_frame = ScreenshotFrame::from_unique_mat(cv::Mat(8, 8, CV_8UC3, cv::Scalar(1, 2, 3)));
            return true;
        }

        void solve_procedure(const std::string& name, bool) override
        {
            // When State B's action runs, State A's slow updater MUST already be completely drained.
            if (slow_in_flight_.load(std::memory_order_acquire) ||
                !slow_finished_.load(std::memory_order_acquire)) {
                observed_clean_drain_.store(false, std::memory_order_release);
            }
            procedures_.push_back(name);
        }

        std::atomic<int> ensure_running_calls_{0};
        std::atomic<int> frames_delivered_{0};

    private:
        std::atomic<bool>& slow_in_flight_;
        std::atomic<bool>& slow_finished_;
        std::atomic<bool>& observed_clean_drain_;
        std::vector<std::string>& procedures_;
    };

    Json doc = {
        {"formation", {{"front", Json::array()}, {"all_appeared_skills", Json::array({"Ako"})}}},
        {"start_state", "state_a"},
        {"actions", {
            {"state_b_act", Json::array({{{"t", "acc"}, {"op", "2"}}})}
        }},
        {"conditions", {
            {"boss_low", {{"type", "boss_health"}, {"op", "C_below"}, {"value", 10}, {"timeout", 5000}}},
            {"cost_ready", {
                {"type", "cost"},
                {"op", "over"},
                {"value", 5.0},
                {"timeout", 5000},
                {"or", Json::array({"boss_low"})}
            }}
        }},
        {"states", {
            {"state_a", {
                {"transitions", Json::array({{{"condition", "cost_ready"}, {"next", "state_b"}}})}
            }},
            {"state_b", {
                {"action", "state_b_act"}
            }}
        }}
    };

    SignalEvent slow_started;
    std::atomic<bool> slow_in_flight{false};
    std::atomic<bool> slow_finished{false};
    std::atomic<bool> observed_clean_drain{true};
    std::vector<std::string> procedures;

    auto session = std::make_unique<CustomBattleSession>(
            slow_in_flight,
            slow_finished,
            observed_clean_drain,
            procedures
    );
    auto* raw_session = session.get();

    AutoFight fight(std::move(session));
    std::vector<std::unique_ptr<BaseDataUpdater>> updaters;
    updaters.push_back(std::make_unique<FastCostAfterSlowStartUpdater>(slow_started));
    updaters.push_back(std::make_unique<SlowBossUpdater>(slow_started, slow_in_flight, slow_finished));

    fight.init_workflow_from_model(parse_checked_workflow(doc), std::move(updaters));
    fight.run_state_transition_loop();

    require(fight.current_state_name() == "state_b", "AutoFight must transition via BattleSessionContext");
    require(raw_session->ensure_running_calls_.load() > 0 && raw_session->frames_delivered_.load() >= 1,
            "AutoFight must drive lifecycle and frames through BattleSessionContext");
    require(procedures.size() == 1 && procedures[0] == "fight_set_acc_phase_2",
            "SessionBattleActionContext must dispatch state_b action through BattleSessionContext");
    require(slow_finished.load() && !slow_in_flight.load() && observed_clean_drain.load(),
            "State transition must drain in-flight updaters before next state's action executes");
}

// 12. Verify BaseDataUpdater::at_fight_page and CostUpdater reuse a persistent FeatureCache across frames
//     via set_frame_and_reset() without per-frame rebuild or FramePool pinning.
void test_persistent_feature_cache_in_updaters(const std::filesystem::path& repo_root)
{
    const auto prev_paths = baas::runtime_paths();
    baas::RuntimePaths paths = baas::RuntimePaths::from_project_dir(repo_root);
    paths.feature_dir = repo_root / "apps" / "BAAS" / "resource" / "feature";
    baas::apply_runtime_paths(paths);
    baas::static_config = BAASStaticConfig::getStaticConfig();
    baas::resource = BAASImageResource::get_instance();
    baas::resource->clear();
    BAASFeature::load();

    // 12a. BaseDataUpdater::at_fight_page persistent cache reuse + FramePool non-pinning.
    {
        BAASImage pause_tmpl(1200, 20, 1216, 32, 0);
        pause_tmpl.image = cv::Mat(12, 16, CV_8UC3);
        for (int y = 0; y < 12; ++y) {
            for (int x = 0; x < 16; ++x) {
                pause_tmpl.image.at<cv::Vec3b>(y, x) = cv::Vec3b(30 + x * 9, 40 + y * 8, 60 + (x + y) * 4);
            }
        }
        pause_tmpl.mean_rgb = BAASImageUtil::get_mean_rgb(pause_tmpl.image);
        baas::resource->set("CN", "zh-cn", "fight", "pause-button", pause_tmpl);

        FramePool pool(4);
        FeatureContext ctx;
        ctx.image_resource_prefix = "CN.zh-cn.";
        ctx.rgb_feature_key = "CN_zh-cn";
        ctx.screen_ratio = 1.0;
        ctx.show_log = false;

        const std::size_t init_before = BaseDataUpdater::at_fight_page_cache_init_count();
        const std::vector<bool> expected_pattern = {true, false, true, false, true};
        for (std::size_t i = 0; i < expected_pattern.size(); ++i) {
            cv::Mat buf = pool.acquire(720, 1280, CV_8UC3);
            buf.setTo(cv::Scalar(0, 0, 0));
            if (expected_pattern[i]) {
                pause_tmpl.image.copyTo(buf(cv::Rect(1200, 20, 16, 12)));
            }
            ctx.frame = ScreenshotFrame::from_published(pool.publish(std::move(buf)), i + 1, 0);
            const bool matched = BaseDataUpdater::at_fight_page(ctx);
            require(matched == expected_pattern[i],
                    "BaseDataUpdater::at_fight_page must reflect frame-to-frame changes via set_frame_and_reset");
            ctx.frame = ScreenshotFrame{};
            require(pool.idle_count() == 1,
                    "BaseDataUpdater::at_fight_page must release FramePool buffer immediately on return");
        }
        const std::size_t init_after = BaseDataUpdater::at_fight_page_cache_init_count();
        require(init_after - init_before == 1,
                "BaseDataUpdater::at_fight_page must initialize persistent FeatureCache only once across frames");
    }

    // 12b. CostUpdater persistent cache reuse across positive/negative/neutral frames + FramePool non-pinning.
    {
        // Build a valid 10-block synthetic white mask inside normal ROI {824, 682, 1146, 698}.
        BAASImage cost_mask(0, 0, 1280, 720, 0);
        cost_mask.image = cv::Mat(720, 1280, CV_8UC3, cv::Scalar(0, 0, 0));
        for (int b = 0; b < 10; ++b) {
            const int x0 = 830 + b * 31;
            const int x1 = x0 + 24;
            cv::rectangle(cost_mask.image, cv::Point(x0, 684), cv::Point(x1, 696), cv::Scalar(255, 255, 255), cv::FILLED);
        }
        cost_mask.mean_rgb = BAASImageUtil::get_mean_rgb(cost_mask.image);
        baas::resource->set("CN", "zh-cn", "plot_cost_mask", "10.0", cost_mask);

        BAASUserConfig user_cfg(Json{
            {"auto_fight", {
                {"detect_max_cost_when", "specify"},
                {"max_cost", 10.0}
            }}
        });
        BattleCatalog catalog;
        catalog.battle_type = "normal";
        catalog.image_resource_prefix = "CN.zh-cn.";
        CostUpdater cost_updater(&user_cfg, catalog);

        FramePool pool(4);
        FeatureContext ctx;
        ctx.image_resource_prefix = "CN.zh-cn.";
        ctx.rgb_feature_key = "CN_zh-cn";
        ctx.screen_ratio = 1.0;
        ctx.show_log = false;

        const int roi_y = baas::static_config->getInt("/BAAS/auto_fight/cost/recognize_y/normal");
        for (int round = 0; round < 6; ++round) {
            cv::Mat buf = pool.acquire(720, 1280, CV_8UC3);
            buf.setTo(cv::Scalar(0, 0, 0));
            const int mode = round % 3;
            if (mode == 0) {
                // Positive sign pixel at (828, 690): RGB in [0..255, 100..255, 210..255] -> BGR=(230, 200, 50).
                buf.at<cv::Vec3b>(690, 828) = cv::Vec3b(230, 200, 50);
                // Fill first 3 blocks at roi_y with positive bar color RGB=(100, 200, 220) -> BGR=(220, 200, 100).
                for (int b = 0; b < 3; ++b) {
                    const int x0 = 830 + b * 31;
                    for (int x = x0; x <= x0 + 24; ++x) {
                        buf.at<cv::Vec3b>(roi_y, x) = cv::Vec3b(220, 200, 100);
                    }
                }
            } else if (mode == 1) {
                // Negative sign pixel at (828, 690): RGB in [160..255, 100..255, 0..120] -> BGR=(50, 180, 220).
                buf.at<cv::Vec3b>(690, 828) = cv::Vec3b(50, 180, 220);
                // Fill first 2 blocks at roi_y with negative bar color RGB=(220, 180, 50) -> BGR=(50, 180, 220).
                for (int b = 0; b < 2; ++b) {
                    const int x0 = 830 + b * 31;
                    for (int x = x0; x <= x0 + 24; ++x) {
                        buf.at<cv::Vec3b>(roi_y, x) = cv::Vec3b(50, 180, 220);
                    }
                }
            }

            ctx.frame = ScreenshotFrame::from_published(pool.publish(std::move(buf)), static_cast<std::uint64_t>(round + 1), 0);
            const double recognized = cost_updater.recognize_cost(ctx.frame.canonical_1280(), ctx);
            if (mode == 0) {
                require(recognized > 2.5 && recognized < 3.5,
                        "CostUpdater positive frame must recognize ~3.0 cost");
            } else if (mode == 1) {
                require(recognized < -1.5 && recognized > -2.5,
                        "CostUpdater negative frame must recognize ~-2.0 cost");
            } else {
                require(recognized == 0.0, "CostUpdater blank frame must return 0.0");
            }
            ctx.frame = ScreenshotFrame{};
            require(pool.idle_count() == 1,
                    "CostUpdater persistent FeatureCache must release FramePool buffer immediately on return");
        }

        require(cost_updater.feature_cache_init_count() == 1,
                "CostUpdater must initialize persistent FeatureCache exactly once across 6 frames");
    }

    // 12c. ScopedFrame exception-safety & concurrent clear()/load(): FramePool slots must never stay pinned
    //      even when first-call init/appear throws or when BAASFeature::clear()/load() fires mid-init.
    {
        // Out-of-bounds template region forces MatchTemplateFeature::appear() to throw ValueError on first call.
        BAASImage oob_tmpl(1200, 20, 1400, 32, 0);
        oob_tmpl.image = cv::Mat(12, 200, CV_8UC3, cv::Scalar(40, 80, 120));
        oob_tmpl.mean_rgb = BAASImageUtil::get_mean_rgb(oob_tmpl.image);
        baas::resource->set("CN", "zh-cn", "fight", "pause-button", oob_tmpl);

        FramePool pool(4);
        FeatureContext ctx;
        ctx.image_resource_prefix = "CN.zh-cn.";
        ctx.rgb_feature_key = "CN_zh-cn";
        ctx.screen_ratio = 1.0;
        ctx.show_log = true; // forces cache re-init on this first throwing call

        cv::Mat buf = pool.acquire(720, 1280, CV_8UC3);
        buf.setTo(cv::Scalar(0, 0, 0));
        auto published = pool.publish(std::move(buf));
        std::weak_ptr<const cv::Mat> frame_obs = published;
        ctx.frame = ScreenshotFrame::from_published(std::move(published), 9001, 0);

        bool threw_oob = false;
        try {
            (void)BaseDataUpdater::at_fight_page(ctx);
        } catch (const baas::ValueError&) {
            threw_oob = true;
        }
        ctx.frame = ScreenshotFrame{};
        require(threw_oob, "OOB template region must throw ValueError during BaseDataUpdater::at_fight_page");
        require(frame_obs.expired() && pool.idle_count() == 1,
                "ScopedFrame must release FramePool slot when BaseDataUpdater::at_fight_page throws");

        // Concurrent BAASFeature::clear()/load() while BaseDataUpdater::at_fight_page & CostUpdater run init().
        BAASImage valid_pause(1200, 20, 1216, 32, 0);
        valid_pause.image = cv::Mat(12, 16, CV_8UC3, cv::Scalar(50, 90, 130));
        valid_pause.mean_rgb = BAASImageUtil::get_mean_rgb(valid_pause.image);
        baas::resource->set("CN", "zh-cn", "fight", "pause-button", valid_pause);

        BAASUserConfig user_cfg(Json{
            {"auto_fight", {
                {"detect_max_cost_when", "specify"},
                {"max_cost", 10.0}
            }}
        });
        BattleCatalog catalog;
        catalog.battle_type = "normal";
        catalog.image_resource_prefix = "CN.zh-cn.";
        CostUpdater cost_updater(&user_cfg, catalog);

        std::atomic<bool> stop_clearer{false};
        std::thread clearer([&]() {
            while (!stop_clearer.load(std::memory_order_acquire)) {
                BAASFeature::clear();
                std::this_thread::yield();
            }
        });

        for (int attempt = 0; attempt < 40; ++attempt) {
            BAASFeature::load();
            cv::Mat race_buf = pool.acquire(720, 1280, CV_8UC3);
            race_buf.setTo(cv::Scalar(0, 0, 0));
            auto race_pub = pool.publish(std::move(race_buf));
            std::weak_ptr<const cv::Mat> race_obs = race_pub;
            ctx.show_log = (attempt % 2 == 0);
            ctx.frame = ScreenshotFrame::from_published(std::move(race_pub), 9100 + static_cast<std::uint64_t>(attempt), 0);
            (void)BaseDataUpdater::at_fight_page(ctx);
            (void)cost_updater.recognize_cost(ctx.frame.canonical_1280(), ctx);
            ctx.frame = ScreenshotFrame{};
            require(race_obs.expired() && pool.idle_count() == 1,
                    "Concurrent BAASFeature::clear()/load() must never pin FramePool slots in persistent FeatureCache");
        }
        stop_clearer.store(true, std::memory_order_release);
        clearer.join();
    }

    BAASFeature::clear();
    baas::resource->clear();
    baas::apply_runtime_paths(prev_paths);
}

// Points the process-wide static config at another root for one scope, then restores the original root.
class ScopedStaticConfigRoot {
public:
    ScopedStaticConfigRoot(const std::filesystem::path& scoped_root, std::filesystem::path restore_root)
        : restore_root_(std::move(restore_root))
    {
        BAASStaticConfig::reset();
        baas::init_path(scoped_root);
        baas::static_config = BAASStaticConfig::getStaticConfig();
    }

    ~ScopedStaticConfigRoot()
    {
        BAASStaticConfig::reset();
        baas::init_path(restore_root_);
        baas::static_config = BAASStaticConfig::getStaticConfig();
    }

    ScopedStaticConfigRoot(const ScopedStaticConfigRoot&) = delete;
    ScopedStaticConfigRoot& operator=(const ScopedStaticConfigRoot&) = delete;

private:
    std::filesystem::path restore_root_;
};

// 13. SkillNameUpdater safety regressions: inert on slot-count mismatch and post-construction catalog growth,
//     never writes into an immutable ScreenshotFrame, tolerates thresholds below the 0.35 stage floor,
//     and matches pure-chromatic (zero luma variance) templates through the BGR fallback.
void test_skill_name_updater_safety_regressions(const std::filesystem::path& repo_root)
{
    baas::init_path(repo_root);
    baas::static_config = BAASStaticConfig::getStaticConfig();
    const auto slot_regions = baas::static_config->get<std::vector<BAASRectangle>>(
            "/BAAS/auto_fight/Skill/slot/match_template_regions"
    );
    require(slot_regions.size() == 3, "repository static.json must define 3 skill slot regions");

    auto textured = [](int w, int h, int seed, int type) {
        cv::Mat img(h, w, type);
        cv::RNG rng(static_cast<std::uint64_t>(seed) * 7919u + 17u);
        rng.fill(img, cv::RNG::UNIFORM, 20, 236);
        return img;
    };
    auto make_skill = [](const std::string& name, const cv::Mat& active) {
        skill_template s;
        s.name = name;
        s.skill_active_templates.push_back(template_info{active, BAASImageUtil::get_mean_rgb(active), {}});
        return s;
    };
    auto run_update = [](SkillNameUpdater& updater,
                         const ScreenshotFrame& frame,
                         std::vector<std::vector<int>> possible) {
        UpdaterRoundRequest req;
        req.round_id = 1;
        req.frame = frame;
        req.prior_skills.assign(possible.size(), slot_skill{});
        req.each_slot_possible_templates = std::move(possible);
        return std::get<SkillNameUpdateResult>(updater.update(req));
    };

    // Slot-count mismatch: the constructor bails out before preparing templates, so update() must stay inert.
    {
        BattleCatalog cat;
        cat.slot_count = 4;
        cat.all_possible_skills.push_back(make_skill("Mismatch", textured(80, 61, 1, CV_8UC3)));
        SkillNameUpdater updater(cat);
        const auto res = run_update(
                updater,
                ScreenshotFrame::from_mat(cv::Mat(720, 1280, CV_8UC3, cv::Scalar(40, 50, 60))),
                {{0}, {0}, {0}}
        );
        require(res.entries.empty(), "SkillNameUpdater must stay inert after a slot-count mismatch");
    }

    // Skills appended after construction have no prepared templates and must be ignored, not indexed.
    {
        BattleCatalog cat;
        cat.slot_count = 3;
        cat.all_possible_skills.push_back(make_skill("Prepared", textured(80, 61, 2, CV_8UC3)));
        SkillNameUpdater updater(cat);
        const cv::Mat late = textured(80, 61, 3, CV_8UC3);
        cat.all_possible_skills.push_back(make_skill("Late", late));

        cv::Mat frame(720, 1280, CV_8UC3, cv::Scalar(30, 40, 50));
        late.copyTo(frame(cv::Rect(slot_regions[0].ul.x + 5, slot_regions[0].ul.y + 7, late.cols, late.rows)));
        UpdaterRoundRequest req;
        req.round_id = 1;
        req.frame = ScreenshotFrame::from_mat(frame);
        req.prior_skills.assign(3, slot_skill{});
        req.prior_skills[2].index = 1;
        req.prior_skills[2].is_active = false;
        req.stop_when_skill_is_activate[1] = true;
        req.each_slot_possible_templates = {{1}, {1, 0}, {}};
        const auto res = std::get<SkillNameUpdateResult>(updater.update(req));
        require(res.entries.empty(), "SkillNameUpdater must ignore skills appended after construction");
    }

    // Pure-chromatic template: two colors with identical BGR2GRAY luma form a zero-variance gray image.
    {
        auto luma = [](const cv::Vec3b& bgr) {
            cv::Mat px(1, 1, CV_8UC3, cv::Scalar(bgr[0], bgr[1], bgr[2]));
            cv::Mat gray;
            cv::cvtColor(px, gray, cv::COLOR_BGR2GRAY);
            return static_cast<int>(gray.at<std::uint8_t>(0, 0));
        };
        const cv::Vec3b color_a(40, 60, 200);
        const int target_luma = luma(color_a);
        std::optional<cv::Vec3b> color_b;
        for (int b = 255; b >= 0 && !color_b.has_value(); --b) {
            for (int g = 0; g < 256; ++g) {
                const cv::Vec3b cand(static_cast<std::uint8_t>(b), static_cast<std::uint8_t>(g), 20);
                if (luma(cand) == target_luma) {
                    color_b = cand;
                    break;
                }
            }
        }
        require(color_b.has_value(), "failed to find an isoluminant color pair");

        cv::Mat chroma(40, 40, CV_8UC3);
        for (int y = 0; y < chroma.rows; ++y) {
            for (int x = 0; x < chroma.cols; ++x) {
                chroma.at<cv::Vec3b>(y, x) = ((x / 8 + y / 8) % 2 == 0) ? color_a : *color_b;
            }
        }
        cv::Mat chroma_gray;
        cv::cvtColor(chroma, chroma_gray, cv::COLOR_BGR2GRAY);
        cv::Scalar gray_mean;
        cv::Scalar gray_std;
        cv::meanStdDev(chroma_gray, gray_mean, gray_std);
        require(gray_std[0] == 0.0, "pure-chromatic template must have zero grayscale variance");

        BattleCatalog cat;
        cat.slot_count = 3;
        cat.all_possible_skills.push_back(make_skill("Chroma", chroma));
        SkillNameUpdater updater(cat);
        cv::Mat frame = textured(1280, 720, 4, CV_8UC3);
        chroma.copyTo(frame(cv::Rect(slot_regions[0].ul.x + 5, slot_regions[0].ul.y + 7, chroma.cols, chroma.rows)));
        const auto res = run_update(updater, ScreenshotFrame::from_mat(frame), {{0}, {}, {}});
        require(res.entries.size() == 1 && res.entries[0].slot_idx == 0 && res.entries[0].skill_idx == 0 &&
                res.entries[0].is_active,
                "SkillNameUpdater must match pure-chromatic templates via the BGR fallback");
    }

    // Full-width continuous slot + threshold below the 0.35 stage floor (scoped temporary static config).
    {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        const auto temp_root = std::filesystem::temp_directory_path() /
                               ("baas_skill_name_safety_" + std::to_string(stamp));
        std::filesystem::create_directories(temp_root / "resource");
        struct TempRootCleanup {
            std::filesystem::path root;
            ~TempRootCleanup()
            {
                std::error_code ec;
                std::filesystem::remove_all(root, ec);
            }
        } cleanup{temp_root};
        {
            std::ofstream ofs(temp_root / "resource" / "static.json", std::ios::binary);
            ofs << R"({"BAAS":{"auto_fight":{"Skill":{"threshold":0.2,"rgb_diff":20,)"
                   R"("slot":{"match_template_regions":[[0,0,1280,64]]}}}}})";
        }
        ScopedStaticConfigRoot scoped_config(temp_root, repo_root);

        const cv::Mat gray_tmpl = textured(40, 40, 5, CV_8UC1);
        const cv::Mat bgr_tmpl = textured(40, 40, 6, CV_8UC3);
        BattleCatalog cat;
        cat.slot_count = 1;
        cat.all_possible_skills.push_back(make_skill("Gray", gray_tmpl));
        cat.all_possible_skills.push_back(make_skill("Bgr", bgr_tmpl));
        SkillNameUpdater updater(cat);

        // A full-width crop of a continuous CV_8UC1 frame is itself continuous.
        cv::Mat gray_frame = textured(1280, 720, 7, CV_8UC1);
        gray_tmpl.copyTo(gray_frame(cv::Rect(300, 10, gray_tmpl.cols, gray_tmpl.rows)));
        const ScreenshotFrame gray_sf = ScreenshotFrame::from_mat(gray_frame);
        const cv::Mat gray_before = gray_sf.native().clone();
        const auto gray_res = run_update(updater, gray_sf, {{0}});
        require(gray_res.entries.size() == 1 && gray_res.entries[0].skill_idx == 0,
                "SkillNameUpdater must match a gray template with a threshold below the stage floor");

        // Same-thread BGR frame with an identically sized slot reuses the thread-local gray buffer.
        cv::Mat bgr_frame(720, 1280, CV_8UC3, cv::Scalar(240, 240, 240));
        bgr_tmpl.copyTo(bgr_frame(cv::Rect(500, 12, bgr_tmpl.cols, bgr_tmpl.rows)));
        const auto bgr_res = run_update(updater, ScreenshotFrame::from_mat(bgr_frame), {{1}});
        require(bgr_res.entries.size() == 1 && bgr_res.entries[0].skill_idx == 1,
                "SkillNameUpdater must match a BGR template with a threshold below the stage floor");
        require(cv::norm(gray_sf.native(), gray_before, cv::NORM_INF) == 0.0,
                "SkillNameUpdater must never write into an immutable ScreenshotFrame");
    }
}

} // namespace

int main(int argc, char** argv)
{
    try {
        const std::filesystem::path repo_root = find_repo_root(argc > 0 ? argv[0] : nullptr);
        require(!repo_root.empty(), "failed to locate BAAS_Cpp repo root");

        test_multi_producer_same_round_completions();
        test_stale_round_race_and_immutable_round_request();
        test_action_fail_transition_and_skill_handler_check();
        test_runtime_event_sink_contract_a();
        test_or_condition_schedules_child_updaters();
        test_scheduler_non_std_exception_and_error_callback_safety();
        test_ocr_updaters_malformed_and_fractional_safety();
        test_fight_procedure_json_features_exist(repo_root);
        test_skill_handler_yolo_coordinate_math_and_history();
        test_yolo_statelessness_and_skill_name_cost(repo_root, argc > 0 ? argv[0] : nullptr);
        test_battle_session_context_and_state_transition_drain();
        test_persistent_feature_cache_in_updaters(repo_root);
        test_skill_name_updater_safety_regressions(repo_root);
        std::cout << "AutoFightExecutionTest PASSED all checks.\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
