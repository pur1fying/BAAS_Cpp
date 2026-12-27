#include "feature/BAASFeature.h"
#include "feature/BaseFeature.h"
#include "feature/FeatureCache.h"
#include "feature/FeatureContext.h"
#include "feature/FilterRGBMatchTemplateFeature.h"
#include "feature/JudgePointRGBRangeFeature.h"
#include "feature/MatchTemplateFeature.h"

#if defined(BAAS_CPP_BAAS_H_) || defined(BAAS_BAAS_H_)
#error "Feature headers must never transitively include BAAS.h!"
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <numeric>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "BAASGlobals.h"
#include "BAASImageResource.h"
#include "RuntimePaths.h"
#include "log/BAASLogSystem.h"
#include "utils/BAASImageUtil.h"
#include "utils/BAASRandomUtil.h"

using baas::BAASFeature;
using baas::BAASPoint;
using baas::FeatureCache;
using baas::FeatureContext;
using baas::FeatureMatchResult;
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

FeatureContext make_default_context()
{
    FeatureContext ctx;
    ctx.image_resource_prefix = "CN.zh-cn.";
    ctx.rgb_feature_key = "CN_zh-cn";
    ctx.screen_ratio = 1.0;
    ctx.show_log = false;
    return ctx;
}

json rgb_feature(
        int x,
        int points = 1
)
{
    return {
        {"feature_type", 2},
        {"rgb_range", {
            {"CN_zh-cn", {
                {"positions", std::vector<std::vector<int>>(points, {x, 1})},
                {"range", std::vector<std::vector<int>>(points, {255, 255, 255, 255, 255, 255})}
            }}
        }}
    };
}

cv::Mat frame(const std::vector<bool>& values)
{
    cv::Mat image(720, 1280, CV_8UC3, cv::Scalar(0, 0, 0));
    for (std::size_t i = 0; i < values.size(); ++i) {
        if (values[i]) {
            image.at<cv::Vec3b>(1, static_cast<int>(i)) = cv::Vec3b(255, 255, 255);
        }
    }
    return image;
}

std::vector<json> make_matrix(json& definitions)
{
    std::vector<json> cases;
    for (int self = -1; self <= 1; ++self) {
        for (int and_count = 0; and_count <= 2; ++and_count) {
            for (int or_count = 0; or_count <= 2; ++or_count) {
                const int count = and_count + or_count;
                std::vector<int> order(count);
                std::iota(order.begin(), order.end(), 0);
                do {
                    for (int mask = 0; mask < (1 << count); ++mask) {
                        const std::string name = "matrix_" + std::to_string(cases.size());
                        json root = (self == -1) ? json::object() : rgb_feature(0);
                        std::vector<std::string> and_names;
                        std::vector<std::string> or_names;
                        for (int child = 0; child < count; ++child) {
                            const std::string child_name = name + "_" + std::to_string(child);
                            const int rank = static_cast<int>(
                                    std::find(order.begin(), order.end(), child) - order.begin()
                            );
                            definitions[child_name] = rgb_feature(child + 1, rank + 1);
                            (child < or_count ? or_names : and_names).push_back(child_name);
                        }
                        root["and_features"] = and_names;
                        root["or_features"] = or_names;
                        definitions[name] = root;

                        int decisive = count;
                        bool expected = (self == -1) ? (and_count != 0) : (self == 1);
                        const bool self_stops = (self != -1) && (
                                count == 0 ||
                                (self == 1 && and_count == 0) ||
                                (self == 0 && or_count == 0)
                        );
                        if (self_stops) {
                            decisive = -1;
                        } else {
                            for (int position = count - 1; position >= 0; --position) {
                                const int child = order[position];
                                const bool is_or = child < or_count;
                                const bool value = (mask & (1 << child)) != 0;
                                const bool last_and = !is_or && std::none_of(
                                        order.begin() + position + 1,
                                        order.end(),
                                        [&](int later) { return later >= or_count; }
                                );
                                if ((is_or && value) ||
                                    (!is_or && !value) ||
                                    (self == -1 && last_and && value)) {
                                    decisive = position;
                                    expected = value;
                                }
                            }
                        }
                        cases.push_back({
                            {"name", name},
                            {"self", self},
                            {"mask", mask},
                            {"order", order},
                            {"decisive", decisive},
                            {"expected", expected}
                        });
                    }
                } while (std::next_permutation(order.begin(), order.end()));
            }
        }
    }
    return cases;
}

void check_matrix(
        FeatureCache& cache,
        const std::vector<json>& cases
)
{
    for (const auto& test : cases) {
        const std::string name = test.at("name");
        const std::vector<int> order = test.at("order");
        const int mask = test.at("mask");
        const int decisive = test.at("decisive");
        std::vector<bool> values(order.size() + 1);
        values[0] = test.at("self") == 1;
        for (std::size_t child = 0; child < order.size(); ++child) {
            values[child + 1] = (mask & (1 << child)) != 0;
        }
        auto image = frame(values);
        cache.set_screenshot(image);
        cache.reset_all();
        const bool expected = test.at("expected");
        require(cache.appear(name) == expected, name + ": result");
        for (std::size_t i = 0; i < values.size(); ++i) {
            values[i] = !values[i];
        }
        auto changed_image = frame(values);
        cache.set_screenshot(changed_image);
        require(cache.appear(name) == expected, name + ": complete root cache");
        for (std::size_t position = 0; position < order.size(); ++position) {
            const int child = order[position];
            const bool old_value = (mask & (1 << child)) != 0;
            const bool visited = static_cast<int>(position) <= decisive;
            require(
                    cache.appear(name + "_" + std::to_string(child)) ==
                            (visited ? old_value : !old_value),
                    name + ": child " + std::to_string(child) + " visited/cache"
            );
        }
    }
}

void check_case(
        FeatureCache& cache,
        const std::string& name,
        const std::vector<bool>& values,
        bool expected,
        const std::vector<std::pair<std::string, bool>>& cache_after_flip
)
{
    auto image = frame(values);
    cache.set_screenshot(image);
    cache.reset_all();
    require(cache.appear(name) == expected, name + ": regression result");
    auto flipped = values;
    for (std::size_t i = 0; i < flipped.size(); ++i) {
        flipped[i] = !flipped[i];
    }
    auto changed = frame(flipped);
    cache.set_screenshot(changed);
    for (const auto& [child, cached_result] : cache_after_flip) {
        require(cache.appear(child) == cached_result, name + ": cache of " + child);
    }
}

void check_templates(FeatureCache& cache)
{
    // Use asymmetric offset region (ul.x=100, ul.y=250, w=16, h=12) to verify center.y uses ul.y.
    baas::BAASImage image(100, 250, 116, 262, 0);
    image.image = cv::Mat(12, 16, CV_8UC3);
    for (int y = 0; y < 12; ++y) {
        for (int x = 0; x < 16; ++x) {
            image.image.at<cv::Vec3b>(y, x) = cv::Vec3b(20 + x * 11, 30 + y * 9, 40 + (x + y) * 5);
        }
    }
    image.mean_rgb = baas::BAASImageUtil::get_mean_rgb(image.image);
    baas::resource->set("CN", "zh-cn", "test", "pattern", image);

    auto screenshot = frame({});
    image.image.copyTo(screenshot(cv::Rect(100, 250, 16, 12)));
    cache.set_screenshot(screenshot);
    cache.reset_all();

    for (const auto& name : {std::string("template"), std::string("filtered")}) {
        FeatureMatchResult output;
        require(cache.appear(name, output, false), name + ": true");
        require(output.matched, name + ": matched flag");
        require(output.center.has_value() && output.max_similarity.has_value(), name + ": output fields");
        require(*output.center == BAASPoint(108, 256), name + ": exact center (ul.x + w/2, ul.y + h/2)");
        require(output.log.empty(), name + ": log must remain empty when show_log=false");

        FeatureMatchResult cached_output;
        cached_output.center = BAASPoint(-99, -99);
        require(cache.appear(name, cached_output, false), name + ": cached true");
        require(*cached_output.center == BAASPoint(-99, -99), name + ": cached hit does not overwrite output");

        cache.reset_feature(name);
        FeatureMatchResult logged_output;
        require(cache.appear(name, logged_output, true), name + ": true with show_log=true");
        require(!logged_output.log.empty(), name + ": log populated when show_log=true");
    }

    auto black = frame({});
    cache.set_screenshot(black);
    cache.reset_all();
    require(!cache.appear("template"), "template: false");
    require(!cache.appear("filtered"), "filtered: false");

    // Missing localized templates (CN/JP/Global absent or null resource) must return false cleanly, never crash.
    baas::resource->remove("CN.zh-cn.test.pattern");
    cache.set_screenshot(screenshot);
    cache.reset_all();
    {
        FeatureMatchResult missing_out;
        require(!cache.appear("template", missing_out, true), "missing MatchTemplate returns false cleanly");
        require(!missing_out.matched && !missing_out.log.empty(), "missing MatchTemplate logs cleanly");
        FeatureMatchResult missing_filtered_out;
        require(!cache.appear("filtered", missing_filtered_out, true),
                "missing FilterRGBMatchTemplate returns false cleanly");
        require(!missing_filtered_out.matched && !missing_filtered_out.log.empty(),
                "missing FilterRGBMatchTemplate logs cleanly");

        for (const std::string& prefix : {std::string("JP.ja-jp."), std::string("Global.en-us.")}) {
            FeatureContext localized_ctx = make_default_context();
            localized_ctx.image_resource_prefix = prefix;
            FeatureCache localized_cache(localized_ctx);
            localized_cache.set_screenshot(screenshot);
            require(!localized_cache.appear("template"), prefix + " missing MatchTemplate must not crash");
            require(!localized_cache.appear("filtered"), prefix + " missing FilterRGBMatchTemplate must not crash");
        }

        baas::BAASImageResource* saved_resource = baas::resource;
        baas::resource = nullptr;
        cache.reset_all();
        const bool null_res_match = cache.appear("template");
        const bool null_res_filter = cache.appear("filtered");
        const double null_res_cost = BAASFeature::get_feature("template").self_average_cost(make_default_context());
        baas::resource = saved_resource;
        require(!null_res_match && !null_res_filter && null_res_cost == 0.0,
                "null resource pointer must return false/0.0 without crashing");
    }

    // A failed child exception must not cache its parent's successful self observation.
    baas::BAASImage out_of_bounds_image(2000, 2000, 2016, 2012, 0);
    out_of_bounds_image.image = image.image.clone();
    out_of_bounds_image.mean_rgb = image.mean_rgb;
    baas::resource->set("CN", "zh-cn", "test", "pattern", out_of_bounds_image);
    auto white = frame({true});
    cache.set_screenshot(white);
    cache.reset_all();
    bool threw = false;
    try {
        (void)cache.appear("exception_parent");
    } catch (const baas::BAASException&) {
        threw = true;
    }
    require(threw, "out-of-bounds template region throws BAASException");

    baas::resource->set("CN", "zh-cn", "test", "pattern", image);
    cache.set_screenshot(black);
    require(!cache.appear("exception_parent"), "exception leaves parent uncached");
}

void check_explicit_set_frame_invalidation_contract(FeatureCache& cache)
{
    const baas::ScreenshotFrame white_frame = baas::ScreenshotFrame::from_mat(frame({true, true}));
    const baas::ScreenshotFrame black_frame = baas::ScreenshotFrame::from_mat(frame({false, false}));

    cache.set_frame_and_reset(white_frame);
    require(cache.appear("p"), "set_frame_and_reset(white) evaluates p == true");

    // Mine #5: set_frame() MUST NOT implicitly invalidate cached appearance results.
    cache.set_frame(black_frame);
    require(cache.appear("p"), "set_frame() must preserve cached result until explicit reset");

    // set_frame_and_reset() MUST invalidate cached appearance results.
    cache.set_frame_and_reset(black_frame);
    require(!cache.appear("p"), "set_frame_and_reset(black) must invalidate cache and evaluate p == false");
}

void check_dag_cycle_detection_and_registry_concurrency(const std::filesystem::path& scratch)
{
    const std::filesystem::path feature_dir = scratch / "resource" / "feature";
    const std::filesystem::path cycle_file = feature_dir / "cycle_probe.json";
    const auto expect_cycle_rejected = [&](const json& cycle_doc, const std::string& label) {
        {
            std::ofstream out(cycle_file, std::ios::trunc);
            out << cycle_doc;
        }
        bool caught_value_error = false;
        try {
            BAASFeature::load();
        } catch (const baas::ValueError&) {
            caught_value_error = true;
        }
        std::filesystem::remove(cycle_file);
        require(caught_value_error, label + ": cyclic feature config must throw ValueError");
        require(BAASFeature::contains("p") && !BAASFeature::contains("cycle_a"),
                label + ": rejected cyclic load must preserve prior valid registry state");
    };

    expect_cycle_rejected({
        {"cycle_a", {{"and_features", {"cycle_a"}}}}
    }, "self-loop and_features");

    expect_cycle_rejected({
        {"cycle_a", {{"or_features", {"cycle_a"}}}}
    }, "self-loop or_features");

    expect_cycle_rejected({
        {"cycle_a", {{"and_features", {"cycle_b"}}}},
        {"cycle_b", {{"or_features", {"cycle_a"}}}}
    }, "2-node mixed and/or cycle");

    expect_cycle_rejected({
        {"cycle_a", {{"and_features", {"cycle_b"}}}},
        {"cycle_b", {{"or_features", {"cycle_c"}}}},
        {"cycle_c", {{"and_features", {"cycle_a"}}}}
    }, "3-node cycle");

    // Valid diamond DAG must be accepted cleanly with zero false positives.
    {
        std::ofstream out(cycle_file, std::ios::trunc);
        out << json{
            {"dag_leaf", rgb_feature(4)},
            {"dag_left", {{"and_features", {"dag_leaf"}}}},
            {"dag_right", {{"or_features", {"dag_leaf"}}}},
            {"dag_top", {{"and_features", {"dag_left", "dag_right"}}}}
        };
    }
    const std::uint64_t gen_before = BAASFeature::generation();
    BAASFeature::load();
    require(BAASFeature::generation() > gen_before, "successful load must advance registry generation");
    require(BAASFeature::contains("dag_top"), "valid diamond DAG must load cleanly");

    // Concurrent BAASFeature registry reads across 8 threads.
    std::atomic<bool> readers_ok{true};
    std::vector<std::thread> readers;
    readers.reserve(8);
    for (int t = 0; t < 8; ++t) {
        readers.emplace_back([&]() {
            FeatureContext ctx = make_default_context();
            FeatureCache local_cache(ctx);
            local_cache.set_frame_and_reset(baas::ScreenshotFrame::from_mat(frame({true, true, true, true, true})));
            for (int iter = 0; iter < 150; ++iter) {
                if (!BAASFeature::contains("dag_top") || BAASFeature::contains("nonexistent_xyz")) {
                    readers_ok.store(false);
                    return;
                }
                const auto feat = BAASFeature::find_feature("dag_top");
                if (!feat || feat->get_name() != "dag_top") {
                    readers_ok.store(false);
                    return;
                }
                if (BAASFeature::get_feature_list().empty()) {
                    readers_ok.store(false);
                    return;
                }
                local_cache.reset_all();
                if (!local_cache.appear("dag_top")) {
                    readers_ok.store(false);
                    return;
                }
                BAASFeature::show();
            }
        });
    }
    for (auto& th : readers) {
        th.join();
    }
    require(readers_ok.load(), "concurrent BAASFeature registry reads must be thread-safe");
    std::filesystem::remove(cycle_file);

    // Non-object root JSON must throw ValueError in Release (never bypassed by stripped assert)
    // and must roll back cleanly without advancing generation().
    for (const std::string& bad_json : {std::string("12345"), std::string("[1, 2, 3]")}) {
        {
            std::ofstream out(cycle_file, std::ios::trunc);
            out << bad_json;
        }
        const std::uint64_t gen_snapshot = BAASFeature::generation();
        bool threw_value_error = false;
        try {
            BAASFeature::load();
        } catch (const baas::ValueError&) {
            threw_value_error = true;
        }
        std::filesystem::remove(cycle_file);
        require(threw_value_error, "non-object feature JSON must throw ValueError: " + bad_json);
        require(BAASFeature::generation() == gen_snapshot,
                "rejected non-object feature JSON must not advance registry generation");
        require(BAASFeature::contains("p") && !BAASFeature::contains(""),
                "rejected non-object feature JSON must preserve prior valid registry state");
    }

    // Depth-22 diamond DAG (2^22 = 4,194,304 paths, 46 nodes) must initialize in linear O(V+E) time
    // via memoized BaseFeature::all_average_cost() rather than stalling exponentially.
    {
        json diamond = json::object();
        diamond["dm_leaf"] = rgb_feature(4);
        for (int level = 0; level < 22; ++level) {
            const std::string child_a = (level == 0) ? "dm_leaf" : ("dm_" + std::to_string(level - 1) + "_a");
            const std::string child_b = (level == 0) ? "dm_leaf" : ("dm_" + std::to_string(level - 1) + "_b");
            diamond["dm_" + std::to_string(level) + "_a"] = {{"and_features", {child_a, child_b}}};
            diamond["dm_" + std::to_string(level) + "_b"] = {{"or_features", {child_a, child_b}}};
        }
        diamond["dm_root"] = {{"and_features", {"dm_21_a", "dm_21_b"}}};
        {
            std::ofstream out(cycle_file, std::ios::trunc);
            out << diamond;
        }
        const auto t0 = std::chrono::steady_clock::now();
        BAASFeature::load();
        FeatureCache diamond_cache(make_default_context());
        const auto root_feat = BAASFeature::find_feature("dm_root");
        require(root_feat != nullptr, "depth-22 diamond DAG must load cleanly");
        const double root_cost = root_feat->all_average_cost(make_default_context());
        const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - t0
        ).count();
        require(root_cost > 0.0 && elapsed_ms < 500,
                "memoized all_average_cost() on depth-22 diamond DAG must finish fast without O(2^D) stall");
        std::filesystem::remove(cycle_file);
        BAASFeature::load();
    }

    // 8-thread concurrent BAASFeature::load() + clear() + FeatureCache::appear() hammer (0 UAF / 0 crashes).
    {
        std::atomic<bool> hammer_ok{true};
        std::atomic<bool> stop_writers{false};
        std::vector<std::thread> threads;
        threads.reserve(8);
        const baas::ScreenshotFrame white_frame = baas::ScreenshotFrame::from_mat(frame({true, true, true, true, true}));

        for (int t = 0; t < 2; ++t) {
            threads.emplace_back([&]() {
                for (int iter = 0; iter < 60 && hammer_ok.load(std::memory_order_relaxed); ++iter) {
                    try {
                        BAASFeature::load();
                    } catch (...) {
                        hammer_ok.store(false, std::memory_order_relaxed);
                        return;
                    }
                }
                stop_writers.store(true, std::memory_order_release);
            });
        }
        threads.emplace_back([&]() {
            while (!stop_writers.load(std::memory_order_acquire) && hammer_ok.load(std::memory_order_relaxed)) {
                BAASFeature::clear();
                std::this_thread::yield();
            }
        });
        for (int t = 0; t < 5; ++t) {
            threads.emplace_back([&]() {
                FeatureContext ctx = make_default_context();
                FeatureCache local_cache(ctx);
                local_cache.set_frame_and_reset(white_frame);
                for (int iter = 0; iter < 250 && hammer_ok.load(std::memory_order_relaxed); ++iter) {
                    try {
                        if (iter % 15 == 0) {
                            local_cache.init(ctx);
                        }
                        local_cache.set_frame_and_reset(white_frame);
                        (void)local_cache.appear("nested");
                        (void)local_cache.appear("p");
                        if (const auto feat = BAASFeature::find_feature("p")) {
                            (void)feat->get_name();
                        }
                    } catch (...) {
                        hammer_ok.store(false, std::memory_order_relaxed);
                        return;
                    }
                }
            });
        }
        for (auto& th : threads) {
            th.join();
        }
        BAASFeature::load();
        require(hammer_ok.load(),
                "8-thread concurrent BAASFeature::load() + clear() + FeatureCache::appear() must not UAF or throw");
    }
}

void check_cache_and_concurrency(
        FeatureCache& first,
        FeatureCache& second
)
{
    auto white = frame({true, true, true, true});
    auto black = frame({false, false, false, false});
    first.set_screenshot(white);
    second.set_screenshot(black);
    first.reset_all();
    second.reset_all();

    require(first.appear("nested"), "nested true");
    require(!second.appear("nested"), "instance isolation");

    first.set_screenshot(black);
    first.reset_feature("nested");
    require(first.appear("nested"), "parent reset preserves child cache");
    first.reset_feature("nested_child");
    require(first.appear("nested"), "child reset preserves parent cache");
    first.reset_all();
    require(!first.appear("nested"), "reset all recalculates");

    first.set_screenshot(white);
    first.reset_all();
    std::atomic<bool> valid{true};
    std::vector<std::thread> threads;
    for (int worker = 0; worker < 6; ++worker) {
        threads.emplace_back([&, worker]() {
            for (int i = 0; i < 100; ++i) {
                if (worker == 0) {
                    first.reset_all();
                } else if (worker == 1) {
                    first.reset_feature("nested_child");
                } else if (!first.appear(i % 2 == 0 ? "nested" : "shared")) {
                    valid.store(false);
                }
            }
        });
    }
    for (auto& thread : threads) {
        thread.join();
    }
    require(valid.load(), "concurrent composite/cache/reset");
    require(!second.appear("nested"), "concurrent instance isolation");

    threads.clear();
    threads.emplace_back([&]() {
        for (int i = 0; i < 100; ++i) {
            first.set_screenshot(i % 2 == 0 ? white : black);
            first.reset_all();
        }
    });
    threads.emplace_back([&]() {
        for (int i = 0; i < 100; ++i) {
            (void)first.appear("nested");
        }
    });
    threads.emplace_back([&]() {
        std::vector<std::string> keys;
        for (int i = 0; i < 100; ++i) {
            baas::resource->keys(keys);
            (void)baas::resource->is_loaded("CN.zh-cn.test.pattern");
        }
    });
    for (auto& thread : threads) {
        thread.join();
    }
}

} // namespace

int main()
{
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    const auto scratch = std::filesystem::temp_directory_path() /
                         ("baas_feature_test_" + std::to_string(stamp) + "_" +
                          std::to_string(baas::BAASRandomUtil::genRandInt(1000, 999999)));
    try {
        std::filesystem::create_directories(scratch / "resource" / "feature");
        baas::apply_runtime_paths(baas::RuntimePaths::from_project_dir(scratch));
        baas::resource = baas::BAASImageResource::get_instance();
        baas::resource->clear();

        json definitions = json::object();
        const auto cases = make_matrix(definitions);
        definitions["p"] = rgb_feature(1);
        definitions["q"] = rgb_feature(2);
        definitions["slow"] = rgb_feature(3, 4);
        definitions["self_false_or_false"] = rgb_feature(0);
        definitions["self_false_or_false"]["or_features"] = {"p", "q"};
        definitions["self_false_and_true_or_false"] = rgb_feature(0);
        definitions["self_false_and_true_or_false"]["and_features"] = {"p"};
        definitions["self_false_and_true_or_false"]["or_features"] = {"q"};
        definitions["and_done"] = {{"and_features", {"p", "q"}}, {"or_features", {"slow"}}};
        definitions["tie_or_first"] = {{"and_features", {"p"}}, {"or_features", {"q"}}};
        definitions["tie_list_order"] = {{"or_features", {"q", "p"}}};
        definitions["tie_and_order"] = {{"and_features", {"q", "p"}}};
        definitions["nested_child"] = {{"or_features", {"p", "q"}}};
        definitions["nested"] = {{"and_features", {"nested_child", "slow"}}};
        definitions["shared"] = {{"and_features", {"nested_child", "nested_child"}}};
        definitions["empty"] = json::object();

        for (int type = 0; type < 2; ++type) {
            definitions[type == 0 ? "template" : "filtered"] = {
                {"feature_type", type},
                {"group", "test"},
                {"name", "pattern"},
                {"threshold", 0.9},
                {"check_mean_rgb", true}
            };
        }
        definitions["exception_parent"] = rgb_feature(0);
        definitions["exception_parent"]["and_features"] = {"template"};
        definitions["exception_parent"]["or_features"] = {"filtered"};
        definitions["hud_default_rgb"] = {
            {"feature_type", 2},
            {"rgb_range", {
                {"default", {
                    {"positions", {{5, 1}}},
                    {"range", {{255, 255, 255, 255, 255, 255}}}
                }},
                {"JP_ja-jp", {
                    {"positions", {{6, 1}}},
                    {"range", {{255, 255, 255, 255, 255, 255}}}
                }}
            }}
        };
        definitions["shared_template"] = {
            {"feature_type", 0},
            {"group", "shared_grp"},
            {"name", "icon"},
            {"threshold", 0.9},
            {"check_mean_rgb", true}
        };

        {
            std::ofstream out(scratch / "resource" / "feature" / "features.json");
            out << definitions;
        }

        BAASFeature::load();
        const FeatureContext default_ctx = make_default_context();
        FeatureCache first(default_ctx);
        FeatureCache second(default_ctx);

        check_case(first, "self_false_or_false", {false, false, false}, false, {{"p", false}, {"q", false}});
        check_case(
                first,
                "self_false_and_true_or_false",
                {false, true, false},
                false,
                {{"p", true}, {"q", false}}
        );
        check_case(
                first,
                "and_done",
                {false, true, true, false},
                true,
                {{"p", true}, {"q", true}, {"slow", true}}
        );
        check_case(first, "tie_or_first", {false, false, true}, true, {{"p", true}, {"q", true}});
        check_case(first, "tie_list_order", {false, true, true}, true, {{"p", false}, {"q", true}});
        check_case(first, "tie_and_order", {false, false, false}, false, {{"p", true}, {"q", false}});
        check_matrix(first, cases);
        check_templates(first);
        check_explicit_set_frame_invalidation_contract(first);
        check_cache_and_concurrency(first, second);
        check_dag_cycle_detection_and_registry_concurrency(scratch);

        require(BAASFeature::get_feature("empty").all_average_cost(default_ctx) == 0.0, "empty cost");
        require(!first.appear("missing"), "unknown feature false");
        require(!std::filesystem::exists(scratch / "output"), "NULL_SINK created no ./output directory");

        // Verify RGB "default" fallback across Global/CN and server-specific override on JP.
        {
            FeatureContext tw_ctx = default_ctx;
            tw_ctx.image_resource_prefix = "Global.zh-tw.";
            tw_ctx.rgb_feature_key = "Global_zh-tw";
            FeatureCache tw_cache(tw_ctx);

            FeatureContext jp_ctx = default_ctx;
            jp_ctx.image_resource_prefix = "JP.ja-jp.";
            jp_ctx.rgb_feature_key = "JP_ja-jp";
            FeatureCache jp_cache(jp_ctx);

            auto img_default_only = frame({false, false, false, false, false, true, false});
            tw_cache.set_screenshot(img_default_only);
            jp_cache.set_screenshot(img_default_only);
            require(tw_cache.appear("hud_default_rgb"), "Global_zh-tw falls back to default rgb_range");
            require(!jp_cache.appear("hud_default_rgb"), "JP_ja-jp uses explicit server override over default");

            auto img_jp_only = frame({false, false, false, false, false, false, true});
            jp_cache.set_screenshot(img_jp_only);
            jp_cache.reset_all();
            require(jp_cache.appear("hud_default_rgb"), "JP_ja-jp matches server-specific coordinate");

            // Verify shared image fallback when <server>.<lang>.<group>.<name> is absent.
            baas::BAASImage shared_img(20, 20, 36, 32, 0);
            shared_img.image = cv::Mat(12, 16, CV_8UC3);
            for (int y = 0; y < 12; ++y) {
                for (int x = 0; x < 16; ++x) {
                    shared_img.image.at<cv::Vec3b>(y, x) = cv::Vec3b(15 + x * 9, 40 + y * 7, 80 + (x + y) * 3);
                }
            }
            shared_img.mean_rgb = baas::BAASImageUtil::get_mean_rgb(shared_img.image);
            // Store directly under "shared.shared_grp.icon" by writing to shared/image_info and loading.
            std::filesystem::create_directories(scratch / "resource" / "image" / "shared" / "image_info");
            std::filesystem::create_directories(scratch / "resource" / "image" / "shared" / "shared_grp");
            cv::imwrite((scratch / "resource" / "image" / "shared" / "shared_grp" / "icon.png").string(), shared_img.image);
            {
                std::ofstream info_out(scratch / "resource" / "image" / "shared" / "image_info" / "shared_grp.json");
                info_out << json{
                    {"group", "shared_grp"},
                    {"path", "shared_grp"},
                    {"image", {{"icon", {{"region", {20, 20, 36, 32}}}}}}
                };
            }
            baas::resource->load("JP", "ja-jp");
            cv::Mat icon_screen = frame({});
            shared_img.image.copyTo(icon_screen(cv::Rect(20, 20, 16, 12)));
            jp_cache.set_screenshot(icon_screen);
            jp_cache.reset_all();
            require(jp_cache.appear("shared_template"), "JP_ja-jp resolves shared.shared_grp.icon fallback");

            // Plan B 1920x1080 test: native original stays 1080p while template features use lazy canonical_1280,
            // and JudgePointRGBRangeFeature samples native pixels with effective_screen_ratio (1.5).
            cv::Mat native_1080;
            cv::resize(icon_screen, native_1080, cv::Size(1920, 1080), 0.0, 0.0, cv::INTER_CUBIC);
            // Set native pixel at 1280-base (6, 1) * 1.5 = (9, 1) for JP_ja-jp RGB feature.
            native_1080.at<cv::Vec3b>(1, 9) = cv::Vec3b(255, 255, 255);
            const baas::ScreenshotFrame hd_frame = baas::ScreenshotFrame::from_unique_mat(std::move(native_1080), 77, 0);
            jp_cache.set_frame_and_reset(hd_frame);
            require(jp_cache.frame().native_width() == 1920 && jp_cache.frame().native_height() == 1080,
                    "FeatureCache preserves native 1920x1080 frame");
            require(jp_cache.appear("shared_template"),
                    "MatchTemplateFeature matches 1080p frame via lazy canonical_1280");
            require(jp_cache.appear("hud_default_rgb"),
                    "JudgePointRGBRangeFeature matches 1080p native pixel via effective_screen_ratio");
        }

        BAASFeature::clear();
        baas::resource->clear();
        baas::BAASLogSystem::shutdown();
        std::error_code ec;
        std::filesystem::remove_all(scratch, ec);

        std::cout << "FeatureComparisonTest PASSED: " << cases.size()
                  << " truth/order cases + template center/similarity + concurrency.\n";
        return 0;
    } catch (const std::exception& error) {
        BAASFeature::clear();
        baas::BAASLogSystem::shutdown();
        std::error_code ec;
        std::filesystem::remove_all(scratch, ec);
        std::cerr << "FeatureComparisonTest FAILED: " << error.what() << '\n';
        return 1;
    }
}
