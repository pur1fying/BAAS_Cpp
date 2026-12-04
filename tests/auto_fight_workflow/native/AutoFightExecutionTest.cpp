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

#include "module/auto_fight/BattleUpdaterScheduler.h"
#include "module/auto_fight/auto_fight.h"
#include "module/auto_fight/workflow/WorkflowParser.h"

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
    req1->screenshot = cv::Mat(16, 16, CV_8UC3, cv::Scalar(77, 77, 77));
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
                            seen_req.screenshot.at<cv::Vec3b>(0, 0) == cv::Vec3b(77, 77, 77) &&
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
    req2->screenshot = cv::Mat(16, 16, CV_8UC3, cv::Scalar(200, 200, 200));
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
        : BaseDataUpdater(nullptr),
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

    [[nodiscard]] BAASLogger* logger() const noexcept override
    {
        return nullptr;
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
                nullptr,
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
                nullptr,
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
                nullptr,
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

} // namespace

int main()
{
    try {
        test_multi_producer_same_round_completions();
        test_stale_round_race_and_immutable_round_request();
        test_action_fail_transition_and_skill_handler_check();
        std::cout << "AutoFight race-free scheduler, immutable round request, and action_fail_transition passed.\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
