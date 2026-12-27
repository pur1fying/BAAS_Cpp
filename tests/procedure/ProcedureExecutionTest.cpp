#include "procedure/AppearThenClickProcedure.h"
#include "procedure/BAASProcedure.h"
#include "procedure/BaseProcedure.h"
#include "procedure/ProcedureContext.h"

#if defined(BAAS_CPP_BAAS_H_) || defined(BAAS_BAAS_H_)
#error "Procedure headers must never transitively include BAAS.h!"
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "BAASExceptions.h"
#include "BAASGlobals.h"
#include "RuntimePaths.h"
#include "feature/BAASFeature.h"
#include "log/BAASLogSystem.h"
#include "utils/BAASRandomUtil.h"

using baas::AppearThenClickProcedure;
using baas::BAASConfig;
using baas::BAASPoint;
using baas::BAASProcedure;
using baas::FeatureMatchResult;
using baas::GameStuckError;
using baas::HumanTakeOverError;
using baas::ProcedureContext;
using baas::ProcedurePatch;
using baas::ProcedureResult;
using baas::TentativeClickPatch;
using baas::TooManyClicksBetweenTwoClicksError;
using nlohmann::json;

namespace {

void require(
        bool condition,
        const std::string& message
)
{
    if (!condition) {
        throw std::runtime_error(message);
    }
}

struct RecordedClick {
    int x = 0;
    int y = 0;
    int count = 0;
    std::string description;
};

class FakeProcedureContext final : public ProcedureContext {
public:
    explicit FakeProcedureContext(long long tick_ms = 100)
        : tick_ms_(tick_ms)
    {
    }

    [[nodiscard]] bool is_running() const override
    {
        return running_;
    }

    void update_screenshot_and_reset_features() override
    {
        if (throw_cancel_on_update_) {
            throw HumanTakeOverError("Cancelled on screenshot refresh");
        }
        ++screenshot_updates_;
        clock_ms_ += tick_ms_;
        if (on_frame_) {
            on_frame_(screenshot_updates_);
        }
    }

    bool feature_appear(
            const std::string& feature_name,
            FeatureMatchResult& result,
            bool show_log
    ) override
    {
        (void)show_log;
        result.clear();
        const bool matched = active_features_.find(feature_name) != active_features_.end();
        result.matched = matched;
        return matched;
    }

    void click(
            int x,
            int y,
            int count,
            std::uint8_t type,
            int offset,
            double click_interval,
            double pre_wait,
            double post_wait,
            const std::string& description
    ) override
    {
        (void)type;
        (void)offset;
        (void)click_interval;
        (void)pre_wait;
        (void)post_wait;
        clicks_.push_back({x, y, count, description});
        if (on_click_) {
            on_click_(clicks_.back());
        }
    }

    [[nodiscard]] long long now_ms() const override
    {
        return clock_ms_;
    }

    bool running_ = true;
    bool throw_cancel_on_update_ = false;
    long long clock_ms_ = 1000;
    long long tick_ms_ = 100;
    int screenshot_updates_ = 0;
    std::set<std::string> active_features_;
    std::vector<RecordedClick> clicks_;
    std::function<void(int)> on_frame_;
    std::function<void(const RecordedClick&)> on_click_;
};

void test_end_match_and_click_progression()
{
    json proc_json = {
        {"procedure_type", 0},
        {"ends", json::array({"page_ready", "alt_ready"})},
        {"max_stuck_time", 5.0},
        {"max_click_times", 6},
        {"possibles", json::array({
            json::array({"popup_confirm", 640, 500, 0.5, 0.0, 0.0, 2, 0.0, 1, 5})
        })}
    };
    AppearThenClickProcedure proc(std::make_unique<BAASConfig>(proc_json));

    FakeProcedureContext ctx(200);
    ctx.active_features_.insert("popup_confirm");
    ctx.on_frame_ = [&](int frame_idx) {
        // Frame 1 (200ms) throttled after initial click at 1000ms (interval=500ms);
        // Frame 3 reaches 1600ms -> second click fires -> reveal alt_ready on Frame 4.
        if (frame_idx >= 4) {
            ctx.active_features_.erase("popup_confirm");
            ctx.active_features_.insert("alt_ready");
        }
    };

    ProcedureResult result;
    proc.implement(ctx, result, nullptr, true);

    require(result.matched_end_feature == "alt_ready", "matched_end_feature must equal alt_ready");
    require(ctx.screenshot_updates_ == 4, "skip_first_screenshot=true must skip frame 0 update");
    require(ctx.clicks_.size() == 2, "500ms click interval must throttle intermediate frames");
    require(
            ctx.clicks_[0].x == 640 && ctx.clicks_[0].y == 500 && ctx.clicks_[0].count == 2,
            "Click coordinates and count must match procedure config"
    );
}

void test_procedure_patch_overrides_and_const_reentrancy()
{
    // Mirrors fight_release_skill_slot_* where default coordinates are [-1, -1].
    json release_json = {
        {"procedure_type", 0},
        {"ends", "slot_unselected"},
        {"max_stuck_time", 5.0},
        {"max_execute_time", 60.0},
        {"possibles", json::array({
            json::array({"slot_selected", -1, -1, 0.2})
        })}
    };
    const AppearThenClickProcedure shared_proc(
            std::make_unique<BAASConfig>(release_json)
    );

    // 1. With ProcedurePatch overriding first possible point and tentative click:
    ProcedurePatch patch;
    patch.override_first_possible_point = BAASPoint{812, 345};
    patch.tentative_click = TentativeClickPatch{true, 812, 345, 0.3};
    patch.max_execute_time_sec = 2.0;

    FakeProcedureContext patched_ctx(150);
    patched_ctx.on_frame_ = [&](int frame_idx) {
        if (frame_idx == 2) {
            // 300ms elapsed with no feature -> tentative click should fire first, then slot_selected appears!
            patched_ctx.active_features_.insert("slot_selected");
        } else if (frame_idx == 3) {
            patched_ctx.active_features_.erase("slot_selected");
            patched_ctx.active_features_.insert("slot_unselected");
        }
    };

    ProcedureResult patched_res;
    shared_proc.implement(patched_ctx, patched_res, &patch, false);
    require(patched_res.matched_end_feature == "slot_unselected", "patched run must reach slot_unselected");
    require(patched_ctx.clicks_.size() == 2, "tentative click + overridden possible click expected");
    require(
            patched_ctx.clicks_[0].description == "Tentative Click" &&
            patched_ctx.clicks_[0].x == 812 && patched_ctx.clicks_[0].y == 345,
            "TentativeClickPatch coordinates must apply"
    );
    require(
            patched_ctx.clicks_[1].description == "slot_selected" &&
            patched_ctx.clicks_[1].x == 812 && patched_ctx.clicks_[1].y == 345,
            "override_first_possible_point must apply without mutating shared procedure"
    );

    // 2. Without patch on the exact same const instance, [-1, -1] must NOT click, proving zero mutation:
    FakeProcedureContext unpatched_ctx(100);
    unpatched_ctx.active_features_.insert("slot_selected");
    unpatched_ctx.on_frame_ = [&](int frame_idx) {
        if (frame_idx >= 2) {
            unpatched_ctx.active_features_.insert("slot_unselected");
        }
    };
    ProcedureResult unpatched_res;
    shared_proc.implement(unpatched_ctx, unpatched_res, nullptr, false);
    require(unpatched_ctx.clicks_.empty(), "Unpatched [-1, -1] possible entry must not click");

    // 3. Concurrent execution of the same const procedure across 8 threads with distinct patches:
    std::vector<std::thread> workers;
    bool all_ok = true;
    for (int t = 0; t < 8; ++t) {
        workers.emplace_back([&, t]() {
            ProcedurePatch thread_patch;
            thread_patch.override_first_possible_point = BAASPoint{100 + t, 200 + t};
            FakeProcedureContext thread_ctx(100);
            thread_ctx.active_features_.insert("slot_selected");
            thread_ctx.on_click_ = [&](const RecordedClick&) {
                thread_ctx.active_features_.erase("slot_selected");
                thread_ctx.active_features_.insert("slot_unselected");
            };
            ProcedureResult thread_res;
            shared_proc.implement(thread_ctx, thread_res, &thread_patch, false);
            if (thread_res.matched_end_feature != "slot_unselected" ||
                thread_ctx.clicks_.size() != 1 ||
                thread_ctx.clicks_[0].x != 100 + t ||
                thread_ctx.clicks_[0].y != 200 + t) {
                all_ok = false;
            }
        });
    }
    for (auto& th : workers) {
        th.join();
    }
    require(all_ok, "Concurrent const AppearThenClickProcedure execution must be 100% isolated");
}

void test_ping_pong_limit_and_timeouts_and_cancellation()
{
    json proc_json = {
        {"procedure_type", 0},
        {"ends", "never_appears"},
        {"max_stuck_time", 3.0},
        {"max_execute_time", 10.0},
        {"max_click_times", 4},
        {"possibles", json::array({
            json::array({"feat_a", 10, 10, 0.0}),
            json::array({"feat_b", 20, 20, 0.0})
        })}
    };
    AppearThenClickProcedure proc(std::make_unique<BAASConfig>(proc_json));

    // 1. Ping-pong between feat_a and feat_b hits max_click_times=4 -> TooManyClicksBetweenTwoClicksError
    {
        FakeProcedureContext ctx(100);
        ctx.on_frame_ = [&](int frame_idx) {
            ctx.active_features_.clear();
            ctx.active_features_.insert((frame_idx % 2 == 0) ? "feat_a" : "feat_b");
        };
        bool caught_ping_pong = false;
        try {
            ProcedureResult res;
            proc.implement(ctx, res, nullptr, false);
        } catch (const TooManyClicksBetweenTwoClicksError&) {
            caught_ping_pong = true;
        }
        require(caught_ping_pong, "Alternating clicks reaching max_click_times must throw TooManyClicksBetweenTwoClicksError");
        require(ctx.clicks_.size() == 4, "Exactly 4 clicks must occur before throwing");
    }

    // 2. max_stuck_time=3.0s with zero features -> GameStuckError("Game stuck.")
    {
        FakeProcedureContext ctx(500);
        bool caught_stuck = false;
        try {
            ProcedureResult res;
            proc.implement(ctx, res, nullptr, false);
        } catch (const GameStuckError& ex) {
            caught_stuck = std::string(ex.what()) == "Game stuck.";
        }
        require(caught_stuck, "No feature within max_stuck_time must throw GameStuckError('Game stuck.')");
    }

    // 3. Patched max_execute_time_sec=1.5s even while a feature keeps appearing -> GameStuckError("Max execute time reached.")
    {
        ProcedurePatch patch;
        patch.max_execute_time_sec = 1.5;
        FakeProcedureContext ctx(400);
        ctx.active_features_.insert("feat_a");
        // Set negative coordinates via separate non-clicking feature or high interval so ping-pong doesn't trigger first:
        json non_click_json = {
            {"procedure_type", 0},
            {"ends", "never_appears"},
            {"max_stuck_time", 20.0},
            {"possibles", json::array({
                json::array({"observe_only", -1, -1, 0.0})
            })}
        };
        AppearThenClickProcedure observe_proc(
                std::make_unique<BAASConfig>(non_click_json)
        );
        ctx.active_features_.clear();
        ctx.active_features_.insert("observe_only");

        bool caught_max_exec = false;
        try {
            ProcedureResult res;
            observe_proc.implement(ctx, res, &patch, false);
        } catch (const GameStuckError& ex) {
            caught_max_exec = std::string(ex.what()) == "Max execute time reached.";
        }
        require(caught_max_exec, "Exceeding max_execute_time_sec must throw GameStuckError('Max execute time reached.')");
    }

    // 4. Cancellation via running_ = false and via HumanTakeOverError
    {
        FakeProcedureContext stopped_ctx(100);
        stopped_ctx.running_ = false;
        ProcedureResult res;
        bool caught_stopped = false;
        try {
            proc.implement(stopped_ctx, res, nullptr, false);
        } catch (const HumanTakeOverError&) {
            caught_stopped = true;
        }
        require(caught_stopped, "Stopped context must throw HumanTakeOverError");
        require(stopped_ctx.screenshot_updates_ == 0, "Stopped context must exit immediately without screenshot refresh");

        FakeProcedureContext cancel_throw_ctx(100);
        cancel_throw_ctx.throw_cancel_on_update_ = true;
        bool caught_cancel = false;
        try {
            proc.implement(cancel_throw_ctx, res, nullptr, false);
        } catch (const HumanTakeOverError&) {
            caught_cancel = true;
        }
        require(caught_cancel, "HumanTakeOverError during screenshot refresh must propagate cleanly");
    }
}

void test_baas_procedure_registry_loads_procedure_type_from_entry()
{
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    const auto scratch = std::filesystem::temp_directory_path() /
                         ("baas_proc_test_" + std::to_string(stamp) + "_" +
                          std::to_string(baas::BAASRandomUtil::genRandInt(1000, 999999)));
    std::filesystem::create_directories(scratch / "resource" / "procedure");
    baas::apply_runtime_paths(baas::RuntimePaths::from_project_dir(scratch));

    json file_json = {
        {"click_flow", {
            {"procedure_type", 0},
            {"ends", "done_feat"}
        }},
        {"base_placeholder", {
            {"procedure_type", -1}
        }}
    };
    {
        std::ofstream out(scratch / "resource" / "procedure" / "sample.json");
        out << file_json;
    }

    BAASProcedure::load();
    require(BAASProcedure::contains("click_flow"), "BAASProcedure::load must register click_flow");
    require(BAASProcedure::contains("base_placeholder"), "BAASProcedure::load must register base_placeholder");

    FakeProcedureContext ctx(100);
    ctx.active_features_.insert("done_feat");
    ProcedureResult res;
    BAASProcedure::get_procedure("click_flow").implement(ctx, res, nullptr, true);
    require(res.matched_end_feature == "done_feat", "Loaded AppearThenClickProcedure must execute");

    bool base_threw = false;
    try {
        BAASProcedure::get_procedure("base_placeholder").implement(ctx, res, nullptr, true);
    } catch (const baas::RuntimeError&) {
        base_threw = true;
    }
    require(
            base_threw,
            "procedure_type=-1 must construct BaseProcedure (verifying procedure_type is read from entry JSON)"
    );

    BAASProcedure::clear();
    std::error_code ec;
    std::filesystem::remove_all(scratch, ec);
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
            if (std::filesystem::is_regular_file(cur / "apps" / "BAAS" / "resource" / "procedure" / "common.json") &&
                std::filesystem::is_regular_file(cur / "apps" / "BAAS" / "resource" / "procedure" / "fight.json") &&
                std::filesystem::is_directory(cur / "apps" / "BAAS" / "resource" / "feature")) {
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

void test_procedure_feature_reference_validation_and_repo_jsons(const char* argv0)
{
    const auto prev_paths = baas::runtime_paths();
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    const auto scratch = std::filesystem::temp_directory_path() /
                         ("baas_proc_val_test_" + std::to_string(stamp) + "_" +
                          std::to_string(baas::BAASRandomUtil::genRandInt(1000, 999999)));
    std::filesystem::create_directories(scratch / "resource" / "feature");
    std::filesystem::create_directories(scratch / "resource" / "procedure");

    // 1. Missing end & possible feature references are reported by validate_feature_references().
    {
        baas::apply_runtime_paths(baas::RuntimePaths::from_project_dir(scratch));
        {
            std::ofstream out(scratch / "resource" / "feature" / "feats.json");
            out << json{
                {"known_end", json::object()},
                {"known_possible", json::object()}
            };
        }
        {
            std::ofstream out(scratch / "resource" / "procedure" / "procs.json");
            out << json{
                {"valid_proc", {
                    {"procedure_type", 0},
                    {"ends", "known_end"},
                    {"possibles", json::array({json::array({"known_possible", 10, 20})})}
                }},
                {"broken_proc", {
                    {"procedure_type", 0},
                    {"ends", json::array({"known_end", "missing_end_feat"})},
                    {"possibles", json::array({
                        json::array({"known_possible", 10, 20}),
                        json::array({"missing_possible_feat", 30, 40})
                    })}
                }}
            };
        }

        baas::BAASFeature::load();
        BAASProcedure::load();

        const auto missing = BAASProcedure::validate_feature_references();
        require(missing.size() == 2, "validate_feature_references must detect exactly 2 missing features");
        require(
                std::find(missing.begin(), missing.end(),
                        std::pair<std::string, std::string>{"broken_proc", "missing_end_feat"}) != missing.end(),
                "validate_feature_references must report missing_end_feat"
        );
        require(
                std::find(missing.begin(), missing.end(),
                        std::pair<std::string, std::string>{"broken_proc", "missing_possible_feat"}) != missing.end(),
                "validate_feature_references must report missing_possible_feat"
        );
    }

    // 2. Real repo apps/BAAS/resource/{feature,procedure} must have zero missing feature refs
    //    and zero obsolete duplicate procedures in common.json.
    const std::filesystem::path repo_root = find_repo_root(argv0);
    require(!repo_root.empty(), "failed to locate BAAS_Cpp repo root");
    {
        baas::RuntimePaths paths = baas::RuntimePaths::from_project_dir(repo_root / "apps" / "BAAS");
        baas::apply_runtime_paths(paths);
        baas::BAASFeature::load();
        BAASProcedure::load();

        const auto missing = BAASProcedure::validate_feature_references();
        require(missing.empty(), "Production procedure JSONs must have zero missing feature references");
        require(BAASProcedure::contains("UI-FROM_PAGE_formation_TO_PAGE_fighting"),
                "common.json must retain UI-FROM_PAGE_formation_TO_PAGE_fighting");
        require(BAASProcedure::contains("UI-GO-TO_fight_pause_page") &&
                BAASProcedure::contains("fight_execute_restart") &&
                BAASProcedure::contains("fight_confirm_skip_animation"),
                "fight.json procedures must be loaded");
        require(!BAASProcedure::contains("UI-GO-TO_PAGE_fight-pause") &&
                !BAASProcedure::contains("fight_confirm_restart"),
                "common.json obsolete duplicate procedures must be removed");

        // Concurrent BAASProcedure reads + non-object JSON rejection.
        std::atomic<bool> ok{true};
        std::vector<std::thread> readers;
        readers.reserve(6);
        for (int t = 0; t < 6; ++t) {
            readers.emplace_back([&]() {
                for (int iter = 0; iter < 100; ++iter) {
                    const auto proc = BAASProcedure::find_procedure("fight_execute_restart");
                    if (!proc ||
                        proc->get_name() != "fight_execute_restart" ||
                        BAASProcedure::get_procedure_list().empty() ||
                        !BAASProcedure::validate_feature_references().empty()) {
                        ok.store(false);
                        return;
                    }
                }
            });
        }
        for (auto& th : readers) {
            th.join();
        }
        require(ok.load(), "Concurrent BAASProcedure registry reads must be thread-safe");
    }

    // Non-object JSON in procedure dir must throw ValueError and preserve prior registry state.
    {
        const std::filesystem::path bad_proc_dir = scratch / "bad_proc";
        std::filesystem::create_directories(bad_proc_dir);
        {
            std::ofstream out(bad_proc_dir / "bad.json", std::ios::trunc);
            out << "12345";
        }
        baas::RuntimePaths bad_paths = baas::runtime_paths();
        bad_paths.procedure_dir = bad_proc_dir;
        baas::apply_runtime_paths(bad_paths);
        bool caught_value_error = false;
        try {
            BAASProcedure::load();
        } catch (const baas::ValueError&) {
            caught_value_error = true;
        }
        require(caught_value_error, "Non-object procedure JSON must throw ValueError");
        require(BAASProcedure::contains("fight_execute_restart"),
                "Rejected non-object procedure JSON must preserve prior valid registry state");
    }

    BAASProcedure::clear();
    baas::BAASFeature::clear();
    baas::apply_runtime_paths(prev_paths);
    std::error_code ec;
    std::filesystem::remove_all(scratch, ec);
}

} // namespace

int main(int argc, char** argv)
{
    try {
        test_end_match_and_click_progression();
        test_procedure_patch_overrides_and_const_reentrancy();
        test_ping_pong_limit_and_timeouts_and_cancellation();
        test_baas_procedure_registry_loads_procedure_type_from_entry();
        test_procedure_feature_reference_validation_and_repo_jsons(argc > 0 ? argv[0] : nullptr);

        baas::BAASLogSystem::shutdown();
        std::cout << "ProcedureExecutionTest PASSED all checks.\n";
        return 0;
    } catch (const std::exception& ex) {
        BAASProcedure::clear();
        baas::BAASFeature::clear();
        baas::BAASLogSystem::shutdown();
        std::cerr << "ProcedureExecutionTest FAILED: " << ex.what() << '\n';
        return 1;
    }
}
