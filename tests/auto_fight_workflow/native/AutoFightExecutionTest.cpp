// Compile-time boundary verification: decoupled auto_fight component headers must not pull in BAAS.h.
#include "module/auto_fight/actions/base_handler.h"
#include "module/auto_fight/conditions/BaseCondition.h"
#include "module/auto_fight/screenshot_data/BaseDataUpdater.h"
#if defined(BAAS_CPP_BAAS_H_) || defined(BAAS_BAAS_H_)
#error "AutoFight condition, updater, and action headers must not include BAAS.h"
#endif

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <future>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "BAASExceptions.h"
#include "module/auto_fight/BattleUpdaterScheduler.h"
#include "module/auto_fight/RuntimeEventSink.h"
#include "module/auto_fight/auto_fight.h"
#include "module/auto_fight/workflow/WorkflowParser.h"
#include "module/auto_fight/workflow/WorkflowResources.h"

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

} // namespace

int main()
{
    try {
        test_multi_producer_same_round_completions();
        test_stale_round_race_and_immutable_round_request();
        test_action_fail_transition_and_skill_handler_check();
        test_runtime_event_sink_contract_a();
        std::cout << "AutoFight race-free scheduler, immutable round request, action_fail_transition, and Contract A passed.\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
