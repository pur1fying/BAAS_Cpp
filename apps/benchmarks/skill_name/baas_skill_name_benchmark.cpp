#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <numeric>
#include <optional>
#include <random>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include <benchmark/benchmark.h>
#include <opencv2/core.hpp>
#include <opencv2/imgcodecs.hpp>
#include <opencv2/imgproc.hpp>

#include "BAASGlobals.h"
#include "config/BAASStaticConfig.h"
#include "module/auto_fight/auto_fight_d.h"
#include "module/auto_fight/screenshot_data/SkillNameUpdater.h"
#include "utils/BAASImageUtil.h"
#include "SkillMatchCandidates.h"

namespace {

constexpr int kSlotCount = 3;
constexpr int kColdPoolSize = 48; // 48 * 1280 * 720 * 3 ~= 132 MiB > 64 MiB L3

struct BenchmarkOptions {
    std::filesystem::path project_root;
    std::filesystem::path screenshot_dir;
    std::optional<int> pin_core;
};

struct SkillAsset {
    std::string name;
    cv::Mat active_bgr;
    cv::Mat l_inactive_bgr;
    cv::Mat r_inactive_bgr;
    cv::Mat active_gray;
    cv::Mat r_inactive_gray;
    cv::Mat active_half_bgr;
    cv::Mat active_half_gray;
    cv::Mat r_inactive_half_gray;
    cv::Mat active_quarter_gray;
    baas::NormalizedTemplate norm_1x_active;
    baas::NormalizedTemplate norm_1x_l_inactive;
    baas::NormalizedTemplate norm_1x_r_inactive;
    baas::NormalizedTemplate norm_half_active;
    baas::NormalizedTemplate norm_half_r_inactive;
    baas::NormalizedTemplate norm_quarter_active;
};

struct AccuracySummary {
    std::string name;
    int top1_correct = 0;
    int total = 0;
    float min_self = 1.0f;
    float max_other = -1.0f;
    float min_margin = 1.0f;
    std::string worst_pair;
};

struct BenchmarkFixture {
    int default_opencv_threads = 1;
    std::array<cv::Rect, kSlotCount> slot_rects{};
    std::vector<SkillAsset> assets;
    baas::BattleCatalog catalog;
    std::unique_ptr<baas::SkillNameUpdater> real_updater;

    // Frame pools: index 0 = Hot, [0..kColdPoolSize-1] = Cold
    std::vector<cv::Mat> frames_active_hit;
    std::vector<cv::Mat> frames_inactive_hit;
    std::vector<cv::Mat> frames_all_miss;
    std::vector<cv::Mat> frames_external;

    // Pre-FFT banks for slot 1/2 (92x76) and half scale (46x38)
    baas::PreFftBank prefft_1x_92;
    baas::PreFftBank prefft_1x_97;
    baas::PreFftBank prefft_half_46;
    baas::PreFftBank prefft_half_48;
};

BenchmarkFixture& fixture()
{
    static BenchmarkFixture instance;
    return instance;
}

double compute_percentile(const std::vector<double>& v, double p)
{
    if (v.empty()) {
        return 0.0;
    }
    std::vector<double> sorted = v;
    std::sort(sorted.begin(), sorted.end());
    const std::size_t idx = std::min(
            sorted.size() - 1,
            static_cast<std::size_t>(std::floor(static_cast<double>(sorted.size() - 1) * p))
    );
    return sorted[idx];
}

template <typename BenchmarkPtr>
BenchmarkPtr attach_percentiles(BenchmarkPtr b)
{
    return b->ComputeStatistics("p50", [](const std::vector<double>& v) { return compute_percentile(v, 0.50); })
            ->ComputeStatistics("p95", [](const std::vector<double>& v) { return compute_percentile(v, 0.95); })
            ->ComputeStatistics("p99", [](const std::vector<double>& v) { return compute_percentile(v, 0.99); });
}

std::filesystem::path detect_project_root(const std::filesystem::path& exe_path)
{
    std::vector<std::filesystem::path> starts = {
        std::filesystem::current_path(),
        exe_path.parent_path()
    };
    for (auto cur : starts) {
        for (int depth = 0; depth < 8 && !cur.empty(); ++depth) {
            if (std::filesystem::exists(cur / "resource" / "static.json") &&
                (std::filesystem::exists(cur / "apps" / "BAAS" / "resource" / "image" / "shared" / "skill" / "active") ||
                 std::filesystem::exists(cur / "apps" / "BAAS" / "resource" / "image" / "CN" / "zh-cn" / "skill" / "active"))) {
                return cur;
            }
            cur = cur.parent_path();
        }
    }
    throw std::runtime_error("Cannot locate BAAS_Cpp project root; pass --resource_root=<path>.");
}

cv::Mat make_deterministic_background(std::uint32_t seed)
{
    cv::Mat frame(720, 1280, CV_8UC3);
    std::mt19937 rng(seed);
    std::uniform_int_distribution<int> dist(20, 185);
    for (int r = 0; r < frame.rows; ++r) {
        auto* ptr = frame.ptr<std::uint8_t>(r);
        for (int c = 0; c < frame.cols * 3; ++c) {
            ptr[c] = static_cast<std::uint8_t>(dist(rng));
        }
    }
    return frame;
}

void build_frame_pools(BenchmarkFixture& fx, const std::filesystem::path& screenshot_dir)
{
    fx.frames_active_hit.reserve(kColdPoolSize);
    fx.frames_inactive_hit.reserve(kColdPoolSize);
    fx.frames_all_miss.reserve(kColdPoolSize);

    for (int i = 0; i < kColdPoolSize; ++i) {
        cv::Mat miss = make_deterministic_background(10000u + static_cast<std::uint32_t>(i) * 97u);

        cv::Mat active = miss.clone();
        for (int s = 0; s < kSlotCount; ++s) {
            const cv::Mat& tmpl = fx.assets[static_cast<std::size_t>(s + 2)].active_bgr;
            tmpl.copyTo(active(cv::Rect(fx.slot_rects[s].x + 6, fx.slot_rects[s].y + 7, tmpl.cols, tmpl.rows)));
        }

        cv::Mat inactive = miss.clone();
        for (int s = 0; s < kSlotCount; ++s) {
            const cv::Mat& tl = fx.assets[static_cast<std::size_t>(s + 2)].l_inactive_bgr;
            const cv::Mat& tr = fx.assets[static_cast<std::size_t>(s + 2)].r_inactive_bgr;
            tl.copyTo(inactive(cv::Rect(fx.slot_rects[s].x + 6, fx.slot_rects[s].y + 7, tl.cols, tl.rows)));
            tr.copyTo(inactive(cv::Rect(fx.slot_rects[s].x + 6 + tl.cols, fx.slot_rects[s].y + 7, tr.cols, tr.rows)));
        }

        fx.frames_all_miss.push_back(std::move(miss));
        fx.frames_active_hit.push_back(std::move(active));
        fx.frames_inactive_hit.push_back(std::move(inactive));
    }

    if (!screenshot_dir.empty() && std::filesystem::exists(screenshot_dir)) {
        for (const auto& entry : std::filesystem::directory_iterator(screenshot_dir)) {
            if (!entry.is_regular_file()) {
                continue;
            }
            const std::string ext = entry.path().extension().string();
            if (ext != ".png" && ext != ".jpg" && ext != ".jpeg" && ext != ".bmp") {
                continue;
            }
            cv::Mat img = cv::imread(entry.path().string());
            if (!img.empty() && img.cols == 1280 && img.rows == 720 && img.type() == CV_8UC3) {
                fx.frames_external.push_back(std::move(img));
            }
        }
    }
}

void init_fixture(const BenchmarkOptions& opts)
{
    auto& fx = fixture();
    fx.default_opencv_threads = cv::getNumThreads();

    baas::init_path(opts.project_root);
    baas::static_config = baas::BAASStaticConfig::getStaticConfig();

    const auto regions = baas::static_config->get<std::vector<baas::BAASRectangle>>(
            "/BAAS/auto_fight/Skill/slot/match_template_regions"
    );
    if (regions.size() != kSlotCount) {
        throw std::runtime_error("Unexpected slot region count in static.json");
    }
    for (int i = 0; i < kSlotCount; ++i) {
        fx.slot_rects[i] = cv::Rect(
                regions[i].ul.x,
                regions[i].ul.y,
                regions[i].lr.x - regions[i].ul.x,
                regions[i].lr.y - regions[i].ul.y
        );
    }

    const auto shared_skill_dir = opts.project_root / "apps" / "BAAS" / "resource" / "image" / "shared" / "skill";
    const auto skill_dir = std::filesystem::exists(shared_skill_dir / "active")
            ? shared_skill_dir
            : (opts.project_root / "apps" / "BAAS" / "resource" / "image" / "CN" / "zh-cn" / "skill");
    std::vector<std::filesystem::path> files;
    for (const auto& entry : std::filesystem::directory_iterator(skill_dir / "active")) {
        if (entry.path().extension() == ".png") {
            files.push_back(entry.path().filename());
        }
    }
    std::sort(files.begin(), files.end());

    fx.catalog.clear();
    fx.catalog.battle_type = "normal";
    fx.catalog.slot_count = kSlotCount;
    fx.catalog.server = "CN";
    fx.catalog.language = "zh-cn";

    std::vector<baas::NormalizedTemplate> all_norm_1x;
    std::vector<baas::NormalizedTemplate> all_norm_half;

    for (const auto& fn : files) {
        SkillAsset asset;
        asset.name = fn.stem().string();
        asset.active_bgr = cv::imread((skill_dir / "active" / fn).string());
        asset.l_inactive_bgr = cv::imread((skill_dir / "l_inactive" / fn).string());
        asset.r_inactive_bgr = cv::imread((skill_dir / "r_inactive" / fn).string());
        if (asset.active_bgr.empty() || asset.l_inactive_bgr.empty() || asset.r_inactive_bgr.empty()) {
            throw std::runtime_error("Failed to load skill PNG for: " + asset.name);
        }

        cv::cvtColor(asset.active_bgr, asset.active_gray, cv::COLOR_BGR2GRAY);
        cv::cvtColor(asset.r_inactive_bgr, asset.r_inactive_gray, cv::COLOR_BGR2GRAY);
        cv::Mat l_inact_gray;
        cv::cvtColor(asset.l_inactive_bgr, l_inact_gray, cv::COLOR_BGR2GRAY);

        cv::resize(asset.active_bgr, asset.active_half_bgr, cv::Size(40, 30), 0.0, 0.0, cv::INTER_AREA);
        cv::resize(asset.active_gray, asset.active_half_gray, cv::Size(40, 30), 0.0, 0.0, cv::INTER_AREA);
        cv::resize(asset.r_inactive_gray, asset.r_inactive_half_gray, cv::Size(19, 30), 0.0, 0.0, cv::INTER_AREA);
        cv::resize(asset.active_gray, asset.active_quarter_gray, cv::Size(20, 15), 0.0, 0.0, cv::INTER_AREA);

        asset.norm_1x_active = baas::build_normalized_template(asset.active_gray);
        asset.norm_1x_l_inactive = baas::build_normalized_template(l_inact_gray);
        asset.norm_1x_r_inactive = baas::build_normalized_template(asset.r_inactive_gray);
        asset.norm_half_active = baas::build_normalized_template(asset.active_half_gray);
        asset.norm_half_r_inactive = baas::build_normalized_template(asset.r_inactive_half_gray);
        asset.norm_quarter_active = baas::build_normalized_template(asset.active_quarter_gray);

        all_norm_1x.push_back(asset.norm_1x_active);
        all_norm_half.push_back(asset.norm_half_active);

        baas::skill_template st;
        st.name = asset.name;
        baas::template_info act_t;
        act_t.template_image = asset.active_bgr;
        act_t.mean_rgb = baas::BAASImageUtil::get_region_mean_rgb(
                asset.active_bgr, cv::Rect(0, 0, asset.active_bgr.cols, asset.active_bgr.rows)
        );
        st.skill_active_templates.push_back(std::move(act_t));

        baas::template_info lin_t;
        lin_t.template_image = asset.l_inactive_bgr;
        lin_t.mean_rgb = baas::BAASImageUtil::get_region_mean_rgb(
                asset.l_inactive_bgr, cv::Rect(0, 0, asset.l_inactive_bgr.cols, asset.l_inactive_bgr.rows)
        );
        st.skill_inactive_templates.push_back(std::move(lin_t));

        baas::template_info rin_t;
        rin_t.template_image = asset.r_inactive_bgr;
        rin_t.mean_rgb = baas::BAASImageUtil::get_region_mean_rgb(
                asset.r_inactive_bgr, cv::Rect(0, 0, asset.r_inactive_bgr.cols, asset.r_inactive_bgr.rows)
        );
        st.skill_inactive_templates.push_back(std::move(rin_t));

        fx.catalog.skill_name_to_index_map[asset.name] = static_cast<int>(fx.catalog.all_possible_skills.size());
        fx.catalog.all_possible_skills.push_back(std::move(st));
        fx.assets.push_back(std::move(asset));
    }

    fx.real_updater = std::make_unique<baas::SkillNameUpdater>(fx.catalog);
    fx.prefft_1x_92.init(cv::Size(92, 76), all_norm_1x);
    fx.prefft_1x_97.init(cv::Size(97, 76), all_norm_1x);
    fx.prefft_half_46.init(cv::Size(46, 38), all_norm_half);
    fx.prefft_half_48.init(cv::Size(48, 38), all_norm_half);

    build_frame_pools(fx, opts.screenshot_dir);
}

baas::UpdaterRoundRequest make_updater_request(
        const cv::Mat& frame,
        int candidate_count
)
{
    baas::UpdaterRoundRequest req;
    req.round_id = 1;
    req.frame = baas::ScreenshotFrame::from_mat(frame);
    req.prior_skills.assign(kSlotCount, baas::slot_skill{});
    req.each_slot_possible_templates.assign(kSlotCount, {});
    for (int s = 0; s < kSlotCount; ++s) {
        req.each_slot_possible_templates[s].reserve(static_cast<std::size_t>(candidate_count));
        for (int idx = 0; idx < candidate_count; ++idx) {
            req.each_slot_possible_templates[s].push_back(idx);
        }
    }
    return req;
}

void verify_simd_and_prefft_equivalence()
{
    const auto& fx = fixture();
    const cv::Mat& frame_act = fx.frames_active_hit[0];
    const cv::Mat& frame_inact = fx.frames_inactive_hit[0];

    baas::SlotPreparedGray slot_1x;
    baas::prepare_slot_gray(frame_act(fx.slot_rects[1]), cv::Size(), slot_1x);
    baas::SlotPreparedGray slot_half;
    baas::prepare_slot_gray(frame_act(fx.slot_rects[1]), cv::Size(46, 38), slot_half);
    baas::SlotPreparedGray slot_quarter;
    baas::prepare_slot_gray(frame_act(fx.slot_rects[1]), cv::Size(23, 19), slot_quarter);

    baas::PreFftSlotWorkspace ws_1x;
    fx.prefft_1x_92.prepare_slot(slot_1x.gray_u8, slot_1x.gray_f32, ws_1x);
    baas::PreFftSlotWorkspace ws_half;
    fx.prefft_half_46.prepare_slot(slot_half.gray_u8, slot_half.gray_f32, ws_half);

    double max_err_simd128 = 0.0;
    double max_err_avx2 = 0.0;
    double max_err_vs_cv = 0.0;
    double max_err_prefft = 0.0;

    for (std::size_t i = 0; i < fx.assets.size(); ++i) {
        const auto& asset = fx.assets[i];

        // 1x active + odd widths (l_inactive 41x61, r_inactive 37x61)
        for (const auto* norm_ptr : {&asset.norm_1x_active, &asset.norm_1x_l_inactive, &asset.norm_1x_r_inactive}) {
            const auto r_scalar = baas::match_zncc_spatial_scalar(slot_1x, *norm_ptr);
            const auto r_128 = baas::match_zncc_spatial_simd128(slot_1x, *norm_ptr);
            const auto r_avx2 = baas::match_zncc_spatial_avx2(slot_1x, *norm_ptr);
            max_err_simd128 = std::max(max_err_simd128, std::abs(double(r_128.score) - double(r_scalar.score)));
            max_err_avx2 = std::max(max_err_avx2, std::abs(double(r_avx2.score) - double(r_scalar.score)));
        }

        // Compare 1x active against OpenCV TM_CCOEFF_NORMED and Pre-FFT
        cv::Mat cv_res;
        cv::matchTemplate(slot_1x.gray_u8, asset.active_gray, cv_res, cv::TM_CCOEFF_NORMED);
        double cv_max = 0.0;
        cv::minMaxLoc(cv_res, nullptr, &cv_max);

        const auto r_avx2 = baas::match_zncc_spatial_dispatch(slot_1x, asset.norm_1x_active);
        const auto r_fft = fx.prefft_1x_92.match_template(i, ws_1x);
        max_err_vs_cv = std::max(max_err_vs_cv, std::abs(double(r_avx2.score) - cv_max));
        max_err_prefft = std::max(max_err_prefft, std::abs(double(r_fft.score) - cv_max));

        // Compare 0.5x and 0.25x
        const auto r_half_sc = baas::match_zncc_spatial_scalar(slot_half, asset.norm_half_active);
        const auto r_half_vx = baas::match_zncc_spatial_dispatch(slot_half, asset.norm_half_active);
        const auto r_half_fft = fx.prefft_half_46.match_template(i, ws_half);
        cv::matchTemplate(slot_half.gray_u8, asset.active_half_gray, cv_res, cv::TM_CCOEFF_NORMED);
        cv::minMaxLoc(cv_res, nullptr, &cv_max);
        max_err_avx2 = std::max(max_err_avx2, std::abs(double(r_half_vx.score) - double(r_half_sc.score)));
        max_err_vs_cv = std::max(max_err_vs_cv, std::abs(double(r_half_vx.score) - cv_max));
        max_err_prefft = std::max(max_err_prefft, std::abs(double(r_half_fft.score) - cv_max));

        const auto r_q_sc = baas::match_zncc_spatial_scalar(slot_quarter, asset.norm_quarter_active);
        const auto r_q_vx = baas::match_zncc_spatial_dispatch(slot_quarter, asset.norm_quarter_active);
        max_err_avx2 = std::max(max_err_avx2, std::abs(double(r_q_vx.score) - double(r_q_sc.score)));
    }

    // Verify saturation spread & frame-diff SIMD parity
    const float sp_sc = baas::mean_bgr_channel_spread_scalar(frame_act(fx.slot_rects[1]));
    const float sp_128 = baas::mean_bgr_channel_spread_simd128(frame_act(fx.slot_rects[1]));
    const float sp_avx = baas::mean_bgr_channel_spread_dispatch(frame_act(fx.slot_rects[1]));
    const float df_sc = baas::mean_abs_diff_u8_scalar(frame_act(fx.slot_rects[1]), frame_inact(fx.slot_rects[1]));
    const float df_128 = baas::mean_abs_diff_u8_simd128(frame_act(fx.slot_rects[1]), frame_inact(fx.slot_rects[1]));
    const float df_avx = baas::mean_abs_diff_u8_dispatch(frame_act(fx.slot_rects[1]), frame_inact(fx.slot_rects[1]));

    const double aux_err = std::max({
        std::abs(double(sp_128) - double(sp_sc)),
        std::abs(double(sp_avx) - double(sp_sc)),
        std::abs(double(df_128) - double(df_sc)),
        std::abs(double(df_avx) - double(df_sc))
    });

    std::cout << "[Correctness Gate] SIMD128 vs Scalar max_err = " << max_err_simd128
              << " | AVX2 vs Scalar max_err = " << max_err_avx2
              << " | Spatial vs OpenCV max_err = " << max_err_vs_cv
              << " | PreFFT vs OpenCV max_err = " << max_err_prefft
              << " | Aux SIMD max_err = " << aux_err << "\n";

    if (max_err_simd128 > 1e-4 || max_err_avx2 > 1e-4 || max_err_vs_cv > 1e-4 ||
        max_err_prefft > 1e-4 || aux_err > 1e-4) {
        throw std::runtime_error("SIMD/Pre-FFT numerical equivalence check failed!");
    }

    // Verify real SkillNameUpdater detects expected indices on active & inactive frames
    auto req_act = make_updater_request(frame_act, 6);
    const auto res_act = std::get<baas::SkillNameUpdateResult>(fx.real_updater->update(req_act));
    if (res_act.entries.size() != kSlotCount) {
        throw std::runtime_error("Real SkillNameUpdater failed to detect 3 active skills in gate check.");
    }
    for (int s = 0; s < kSlotCount; ++s) {
        if (res_act.entries[s].skill_idx != s + 2 || !res_act.entries[s].is_active) {
            throw std::runtime_error("Real SkillNameUpdater active skill mismatch in gate check.");
        }
    }

    auto req_inact = make_updater_request(frame_inact, 6);
    const auto res_inact = std::get<baas::SkillNameUpdateResult>(fx.real_updater->update(req_inact));
    if (res_inact.entries.size() != kSlotCount) {
        throw std::runtime_error("Real SkillNameUpdater failed to detect 3 inactive skills in gate check.");
    }
    for (int s = 0; s < kSlotCount; ++s) {
        if (res_inact.entries[s].skill_idx != s + 2 || res_inact.entries[s].is_active) {
            throw std::runtime_error("Real SkillNameUpdater inactive skill mismatch in gate check.");
        }
    }
}

void verify_accuracy_matrix()
{
    const auto& fx = fixture();
    const int n = static_cast<int>(fx.assets.size());

    // Build 26 test slot ROIs (92x76) for ACTIVE and r_inactive
    std::vector<cv::Mat> active_slots(static_cast<std::size_t>(n));
    std::vector<cv::Mat> rinact_slots(static_cast<std::size_t>(n));
    float min_active_spread = 255.0f;
    float max_linact_spread = 0.0f;
    float max_rinact_spread = 0.0f;

    for (int i = 0; i < n; ++i) {
        cv::Mat bg = make_deterministic_background(777u + static_cast<std::uint32_t>(i));
        cv::Mat slot_a = bg(fx.slot_rects[1]).clone();
        const cv::Mat& ta = fx.assets[i].active_bgr;
        ta.copyTo(slot_a(cv::Rect(6, 7, ta.cols, ta.rows)));
        active_slots[i] = std::move(slot_a);

        cv::Mat slot_r = bg(fx.slot_rects[1]).clone();
        const cv::Mat& tl = fx.assets[i].l_inactive_bgr;
        const cv::Mat& tr = fx.assets[i].r_inactive_bgr;
        tl.copyTo(slot_r(cv::Rect(6, 7, tl.cols, tl.rows)));
        tr.copyTo(slot_r(cv::Rect(6 + tl.cols, 7, tr.cols, tr.rows)));
        rinact_slots[i] = std::move(slot_r);

        min_active_spread = std::min(min_active_spread, baas::mean_bgr_channel_spread_dispatch(ta));
        max_linact_spread = std::max(max_linact_spread, baas::mean_bgr_channel_spread_dispatch(tl));
        max_rinact_spread = std::max(max_rinact_spread, baas::mean_bgr_channel_spread_dispatch(tr));
    }

    auto eval_mode = [&](const std::string& mode_name, const std::vector<cv::Mat>& queries, auto score_fn) {
        AccuracySummary sum;
        sum.name = mode_name;
        sum.total = n;
        for (int q = 0; q < n; ++q) {
            float self_score = -2.0f;
            float best_other = -2.0f;
            int best_other_idx = -1;
            int top1_idx = -1;
            float top1_score = -2.0f;
            for (int t = 0; t < n; ++t) {
                const float sc = score_fn(queries[q], t);
                if (sc > top1_score) {
                    top1_score = sc;
                    top1_idx = t;
                }
                if (t == q) {
                    self_score = sc;
                } else if (sc > best_other) {
                    best_other = sc;
                    best_other_idx = t;
                }
            }
            if (top1_idx == q) {
                sum.top1_correct++;
            }
            sum.min_self = std::min(sum.min_self, self_score);
            sum.max_other = std::max(sum.max_other, best_other);
            const float margin = self_score - best_other;
            if (margin < sum.min_margin) {
                sum.min_margin = margin;
                sum.worst_pair = fx.assets[q].name + " vs " + fx.assets[best_other_idx].name;
            }
        }
        std::cout << "  " << std::left << std::setw(42) << sum.name
                  << " | Top1=" << sum.top1_correct << "/" << sum.total
                  << " | min_self=" << std::fixed << std::setprecision(4) << sum.min_self
                  << " | max_other=" << sum.max_other
                  << " | min_margin=" << sum.min_margin
                  << " (" << sum.worst_pair << ")\n";
        if (sum.top1_correct != sum.total) {
            throw std::runtime_error("Accuracy gate failed for mode: " + sum.name);
        }
    };

    std::cout << "\n[Accuracy Gate] 26-Way Closed-Set Discrimination Matrix:\n";
    eval_mode("ACTIVE: OpenCV 1.0x BGR (80x61)", active_slots, [&](const cv::Mat& q, int t) {
        cv::Mat res;
        cv::matchTemplate(q, fx.assets[t].active_bgr, res, cv::TM_CCOEFF_NORMED);
        double mv = 0.0;
        cv::minMaxLoc(res, nullptr, &mv);
        return static_cast<float>(mv);
    });
    eval_mode("ACTIVE: OpenCV 1.0x Gray (80x61)", active_slots, [&](const cv::Mat& q, int t) {
        cv::Mat g, res;
        cv::cvtColor(q, g, cv::COLOR_BGR2GRAY);
        cv::matchTemplate(g, fx.assets[t].active_gray, res, cv::TM_CCOEFF_NORMED);
        double mv = 0.0;
        cv::minMaxLoc(res, nullptr, &mv);
        return static_cast<float>(mv);
    });
    eval_mode("ACTIVE: SIMD/OpenCV 0.5x Gray (40x30)", active_slots, [&](const cv::Mat& q, int t) {
        baas::SlotPreparedGray sp;
        baas::prepare_slot_gray(q, cv::Size(46, 38), sp);
        return baas::match_zncc_spatial_dispatch(sp, fx.assets[t].norm_half_active).score;
    });
    eval_mode("ACTIVE: OpenCV 0.5x BGR (40x30)", active_slots, [&](const cv::Mat& q, int t) {
        cv::Mat h, res;
        cv::resize(q, h, cv::Size(46, 38), 0.0, 0.0, cv::INTER_AREA);
        cv::matchTemplate(h, fx.assets[t].active_half_bgr, res, cv::TM_CCOEFF_NORMED);
        double mv = 0.0;
        cv::minMaxLoc(res, nullptr, &mv);
        return static_cast<float>(mv);
    });
    eval_mode("ACTIVE: SIMD 0.25x Gray Coarse (20x15)", active_slots, [&](const cv::Mat& q, int t) {
        baas::SlotPreparedGray sp;
        baas::prepare_slot_gray(q, cv::Size(23, 19), sp);
        return baas::match_zncc_spatial_dispatch(sp, fx.assets[t].norm_quarter_active).score;
    });
    eval_mode("INACTIVE: SIMD 0.5x r_inactive (19x30)", rinact_slots, [&](const cv::Mat& q, int t) {
        baas::SlotPreparedGray sp;
        baas::prepare_slot_gray(q, cv::Size(46, 38), sp);
        return baas::match_zncc_spatial_dispatch(sp, fx.assets[t].norm_half_r_inactive).score;
    });

    // Verify production SkillNameUpdater achieves 26/26 Top-1 on both ACTIVE and INACTIVE frames
    // when searching across all 26 skills in slot 1.
    int prod_active_ok = 0;
    int prod_inactive_ok = 0;
    std::vector<int> all_candidates(static_cast<std::size_t>(n));
    std::iota(all_candidates.begin(), all_candidates.end(), 0);
    for (int q = 0; q < n; ++q) {
        cv::Mat frame_a = make_deterministic_background(9000u + static_cast<std::uint32_t>(q));
        active_slots[q].copyTo(frame_a(fx.slot_rects[1]));
        baas::UpdaterRoundRequest req_a;
        req_a.round_id = static_cast<std::uint64_t>(q + 1);
        req_a.frame = baas::ScreenshotFrame::from_mat(frame_a);
        req_a.prior_skills.assign(kSlotCount, baas::slot_skill{});
        req_a.each_slot_possible_templates = {{}, all_candidates, {}};
        const auto res_a = std::get<baas::SkillNameUpdateResult>(fx.real_updater->update(req_a));
        if (res_a.entries.size() == 1 && res_a.entries[0].slot_idx == 1 &&
            res_a.entries[0].skill_idx == q && res_a.entries[0].is_active) {
            ++prod_active_ok;
        }

        cv::Mat frame_i = make_deterministic_background(9500u + static_cast<std::uint32_t>(q));
        rinact_slots[q].copyTo(frame_i(fx.slot_rects[1]));
        baas::UpdaterRoundRequest req_i;
        req_i.round_id = static_cast<std::uint64_t>(q + 1);
        req_i.frame = baas::ScreenshotFrame::from_mat(frame_i);
        req_i.prior_skills.assign(kSlotCount, baas::slot_skill{});
        req_i.each_slot_possible_templates = {{}, all_candidates, {}};
        const auto res_i = std::get<baas::SkillNameUpdateResult>(fx.real_updater->update(req_i));
        if (res_i.entries.size() == 1 && res_i.entries[0].slot_idx == 1 &&
            res_i.entries[0].skill_idx == q && !res_i.entries[0].is_active) {
            ++prod_inactive_ok;
        }
    }
    std::cout << "  " << std::left << std::setw(42) << "PROD SkillNameUpdater: ACTIVE 26-way"
              << " | Top1=" << prod_active_ok << "/" << n << "\n"
              << "  " << std::left << std::setw(42) << "PROD SkillNameUpdater: INACTIVE 26-way"
              << " | Top1=" << prod_inactive_ok << "/" << n << "\n";
    if (prod_active_ok != n || prod_inactive_ok != n) {
        throw std::runtime_error("Production SkillNameUpdater 26-way accuracy gate failed!");
    }

    std::cout << "[Active-State Gate] BGR Channel Spread (max-min): "
              << "active_min=" << std::fixed << std::setprecision(2) << min_active_spread
              << " | l_inactive_max=" << max_linact_spread
              << " | r_inactive_max=" << max_rinact_spread << "\n\n";
}

// ============================================================================
// STAGE 1: Controlled Single-Factor Ablation (Why low-res matchTemplate is slow)
// ============================================================================

void BM_S1_Resolution(benchmark::State& state)
{
    cv::setNumThreads(1);
    const int scale_pct = static_cast<int>(state.range(0));
    const bool is_bgr = state.range(1) != 0;
    const auto& fx = fixture();

    const cv::Size slot_sz(
            std::max(16, (92 * scale_pct) / 100),
            std::max(14, (76 * scale_pct) / 100)
    );
    const cv::Size tmpl_sz(
            std::max(12, (80 * scale_pct) / 100),
            std::max(10, (61 * scale_pct) / 100)
    );

    cv::Mat slot_base = fx.frames_all_miss[0](fx.slot_rects[1]);
    cv::Mat slot_img;
    cv::Mat tmpl_img;
    if (is_bgr) {
        cv::resize(slot_base, slot_img, slot_sz, 0.0, 0.0, cv::INTER_AREA);
        cv::resize(fx.assets[0].active_bgr, tmpl_img, tmpl_sz, 0.0, 0.0, cv::INTER_AREA);
    } else {
        cv::Mat g;
        cv::cvtColor(slot_base, g, cv::COLOR_BGR2GRAY);
        cv::resize(g, slot_img, slot_sz, 0.0, 0.0, cv::INTER_AREA);
        cv::resize(fx.assets[0].active_gray, tmpl_img, tmpl_sz, 0.0, 0.0, cv::INTER_AREA);
    }

    cv::Mat res;
    for (auto _ : state) {
        cv::matchTemplate(slot_img, tmpl_img, res, cv::TM_CCOEFF_NORMED);
        double mv = 0.0;
        cv::minMaxLoc(res, nullptr, &mv);
        benchmark::DoNotOptimize(mv);
        benchmark::ClobberMemory();
    }
    state.counters["dft_w"] = cv::getOptimalDFTSize(slot_sz.width);
    state.counters["dft_h"] = cv::getOptimalDFTSize(slot_sz.height);
}

void BM_S1_DftBucket(benchmark::State& state)
{
    cv::setNumThreads(1);
    const int slot_w = static_cast<int>(state.range(0));
    const bool is_bgr = state.range(1) != 0;
    const auto& fx = fixture();

    cv::Mat slot_roi = fx.frames_all_miss[0](cv::Rect(851, 594, slot_w, 76));
    cv::Mat slot_img = is_bgr ? slot_roi.clone() : cv::Mat();
    if (!is_bgr) {
        cv::cvtColor(slot_roi, slot_img, cv::COLOR_BGR2GRAY);
    }
    const cv::Mat& tmpl_img = is_bgr ? fx.assets[0].active_bgr : fx.assets[0].active_gray;

    cv::Mat res;
    for (auto _ : state) {
        cv::matchTemplate(slot_img, tmpl_img, res, cv::TM_CCOEFF_NORMED);
        double mv = 0.0;
        cv::minMaxLoc(res, nullptr, &mv);
        benchmark::DoNotOptimize(mv);
        benchmark::ClobberMemory();
    }
    state.counters["opt_dft_w"] = cv::getOptimalDFTSize(slot_w);
}

void BM_S1_TemplateSize_OpenCvVsSpatial(benchmark::State& state)
{
    cv::setNumThreads(1);
    const int tmpl_kind = static_cast<int>(state.range(0)); // 0:80x61, 1:41x61, 2:37x61, 3:20x20
    const bool use_spatial_simd = state.range(1) != 0;
    const auto& fx = fixture();

    baas::SlotPreparedGray slot;
    baas::prepare_slot_gray(fx.frames_all_miss[0](fx.slot_rects[1]), cv::Size(), slot);

    cv::Mat tmpl_u8;
    if (tmpl_kind == 0) {
        tmpl_u8 = fx.assets[0].active_gray;
    } else if (tmpl_kind == 1) {
        cv::cvtColor(fx.assets[0].l_inactive_bgr, tmpl_u8, cv::COLOR_BGR2GRAY);
    } else if (tmpl_kind == 2) {
        tmpl_u8 = fx.assets[0].r_inactive_gray;
    } else {
        tmpl_u8 = fx.assets[0].active_gray(cv::Rect(30, 20, 20, 20)).clone();
    }
    const baas::NormalizedTemplate norm = baas::build_normalized_template(tmpl_u8);

    cv::Mat res;
    for (auto _ : state) {
        if (use_spatial_simd) {
            auto r = baas::match_zncc_spatial_dispatch(slot, norm);
            benchmark::DoNotOptimize(r.score);
        } else {
            cv::matchTemplate(slot.gray_u8, tmpl_u8, res, cv::TM_CCOEFF_NORMED);
            double mv = 0.0;
            cv::minMaxLoc(res, nullptr, &mv);
            benchmark::DoNotOptimize(mv);
        }
        benchmark::ClobberMemory();
    }
    state.counters["tmpl_px"] = tmpl_u8.cols * tmpl_u8.rows;
}

void BM_S1_MatchMethod(benchmark::State& state)
{
    cv::setNumThreads(1);
    const int method_idx = static_cast<int>(state.range(0));
    const bool is_bgr = state.range(1) != 0;
    const auto& fx = fixture();

    static constexpr int kMethods[3] = {
        cv::TM_CCOEFF_NORMED,
        cv::TM_CCORR_NORMED,
        cv::TM_SQDIFF_NORMED
    };
    const int method = kMethods[method_idx];

    cv::Mat slot_roi = fx.frames_all_miss[0](fx.slot_rects[1]);
    cv::Mat slot_img = is_bgr ? slot_roi : cv::Mat();
    if (!is_bgr) {
        cv::cvtColor(slot_roi, slot_img, cv::COLOR_BGR2GRAY);
    }
    const cv::Mat& tmpl_img = is_bgr ? fx.assets[0].active_bgr : fx.assets[0].active_gray;

    cv::Mat res;
    for (auto _ : state) {
        cv::matchTemplate(slot_img, tmpl_img, res, method);
        double v0 = 0.0;
        double v1 = 0.0;
        cv::minMaxLoc(res, &v0, &v1);
        benchmark::DoNotOptimize(v0);
        benchmark::DoNotOptimize(v1);
        benchmark::ClobberMemory();
    }
}

void BM_S1_MemoryLayout_BGR(benchmark::State& state)
{
    cv::setNumThreads(1);
    const int layout = static_cast<int>(state.range(0)); // 0: non-contig ROI, 1: contig clone, 2: float32
    const auto& fx = fixture();

    cv::Mat roi = fx.frames_all_miss[0](fx.slot_rects[1]);
    cv::Mat contig = roi.clone();
    cv::Mat f32_slot;
    cv::Mat f32_tmpl;
    contig.convertTo(f32_slot, CV_32F);
    fx.assets[0].active_bgr.convertTo(f32_tmpl, CV_32F);

    cv::Mat res;
    for (auto _ : state) {
        if (layout == 0) {
            cv::matchTemplate(roi, fx.assets[0].active_bgr, res, cv::TM_CCOEFF_NORMED);
        } else if (layout == 1) {
            cv::matchTemplate(contig, fx.assets[0].active_bgr, res, cv::TM_CCOEFF_NORMED);
        } else {
            cv::matchTemplate(f32_slot, f32_tmpl, res, cv::TM_CCOEFF_NORMED);
        }
        double mv = 0.0;
        cv::minMaxLoc(res, nullptr, &mv);
        benchmark::DoNotOptimize(mv);
        benchmark::ClobberMemory();
    }
}

void BM_S1_OpenCvThreads_BGR97(benchmark::State& state)
{
    const auto& fx = fixture();
    const int threads = state.range(0) == 0 ? 1 : fx.default_opencv_threads;
    if (state.thread_index() == 0) {
        cv::setNumThreads(threads);
    }

    cv::Mat roi = fx.frames_all_miss[0](fx.slot_rects[0]);
    cv::Mat res;
    for (auto _ : state) {
        cv::matchTemplate(roi, fx.assets[0].active_bgr, res, cv::TM_CCOEFF_NORMED);
        double mv = 0.0;
        cv::minMaxLoc(res, nullptr, &mv);
        benchmark::DoNotOptimize(mv);
        benchmark::ClobberMemory();
    }
    if (state.thread_index() == 0) {
        cv::setNumThreads(1);
    }
}

void BM_S1_RealSkillNameUpdater(benchmark::State& state)
{
    cv::setNumThreads(1);
    const int scenario = static_cast<int>(state.range(0)); // 0:Act6, 1:Inact6, 2:Miss6, 3:Miss10
    const bool cold = state.range(1) != 0;
    const auto& fx = fixture();

    const std::vector<cv::Mat>* pool = &fx.frames_all_miss;
    int candidates = 6;
    if (scenario == 0) {
        pool = &fx.frames_active_hit;
        candidates = 6;
    } else if (scenario == 1) {
        pool = &fx.frames_inactive_hit;
        candidates = 6;
    } else if (scenario == 2) {
        pool = &fx.frames_all_miss;
        candidates = 6;
    } else {
        pool = &fx.frames_all_miss;
        candidates = 10;
    }

    std::vector<baas::UpdaterRoundRequest> reqs;
    const std::size_t count = cold ? pool->size() : 1u;
    reqs.reserve(count);
    for (std::size_t i = 0; i < count; ++i) {
        reqs.push_back(make_updater_request((*pool)[i], candidates));
    }

    std::size_t idx = 0;
    for (auto _ : state) {
        auto result = fx.real_updater->update(reqs[idx]);
        benchmark::DoNotOptimize(result);
        benchmark::ClobberMemory();
        if (cold) {
            idx = (idx + 1u) % count;
        }
    }
}

// ============================================================================
// STAGE 2: Efficient Alternative Algorithms (3-Slot End-to-End, 1T OpenCV)
// ============================================================================

const std::vector<cv::Mat>& select_pool(int scenario)
{
    const auto& fx = fixture();
    if (!fx.frames_external.empty() && scenario == 3) {
        return fx.frames_external;
    }
    if (scenario == 0) {
        return fx.frames_active_hit;
    }
    if (scenario == 1) {
        return fx.frames_inactive_hit;
    }
    return fx.frames_all_miss;
}

// impl: 0=Scalar, 1=SIMD128, 2=AVX2; scale: 0=1.0x, 1=0.5x, 2=0.5x_tight(+-3px)
void BM_S2_SpatialZncc(benchmark::State& state)
{
    cv::setNumThreads(1);
    const int impl = static_cast<int>(state.range(0));
    const int scale_mode = static_cast<int>(state.range(1));
    const int candidates = static_cast<int>(state.range(2)); // 6 or 10
    const bool cold = state.range(3) != 0;
    const auto& fx = fixture();

    const auto& pool = fx.frames_all_miss; // Worst-case all-miss across 3 slots
    const std::size_t count = cold ? pool.size() : 1u;
    const cv::Size half_sz(46, 38);
    const cv::Rect tight_bounds(0, 0, 7, 7); // +-3px around expected (3, 3)

    baas::SlotPreparedGray slot_ws;
    std::size_t idx = 0;
    for (auto _ : state) {
        const cv::Mat& frame = pool[idx];
        float acc_score = 0.0f;
        for (int s = 0; s < kSlotCount; ++s) {
            const cv::Mat roi = frame(fx.slot_rects[s]);
            if (scale_mode == 0) {
                baas::prepare_slot_gray(roi, cv::Size(), slot_ws);
            } else {
                baas::prepare_slot_gray(roi, half_sz, slot_ws);
            }
            const cv::Rect bounds = (scale_mode == 2) ? tight_bounds : cv::Rect{};
            for (int c = 0; c < candidates; ++c) {
                const auto& tmpl = (scale_mode == 0)
                        ? fx.assets[c].norm_1x_active
                        : fx.assets[c].norm_half_active;
                baas::ZnccMatchResult r;
                if (impl == 0) {
                    r = baas::match_zncc_spatial_scalar(slot_ws, tmpl, bounds);
                } else if (impl == 1) {
                    r = baas::match_zncc_spatial_simd128(slot_ws, tmpl, bounds);
                } else {
                    r = baas::match_zncc_spatial_avx2(slot_ws, tmpl, bounds);
                }
                acc_score += r.score;
            }
            acc_score += baas::mean_bgr_channel_spread_dispatch(roi);
        }
        benchmark::DoNotOptimize(acc_score);
        benchmark::ClobberMemory();
        if (cold) {
            idx = (idx + 1u) % count;
        }
    }
}

void BM_S2_PreFft(benchmark::State& state)
{
    cv::setNumThreads(1);
    const bool half_scale = state.range(0) != 0;
    const int candidates = static_cast<int>(state.range(1));
    const bool cold = state.range(2) != 0;
    const auto& fx = fixture();

    const auto& pool = fx.frames_all_miss;
    const std::size_t count = cold ? pool.size() : 1u;

    baas::SlotPreparedGray slot_ws;
    baas::PreFftSlotWorkspace fft_ws;
    std::size_t idx = 0;

    for (auto _ : state) {
        const cv::Mat& frame = pool[idx];
        float acc_score = 0.0f;
        for (int s = 0; s < kSlotCount; ++s) {
            const cv::Mat roi = frame(fx.slot_rects[s]);
            const baas::PreFftBank* bank = nullptr;
            if (half_scale) {
                baas::prepare_slot_gray(roi, cv::Size(46, 38), slot_ws);
                bank = &fx.prefft_half_46;
            } else {
                baas::prepare_slot_gray(roi, cv::Size(), slot_ws);
                bank = (s == 0) ? &fx.prefft_1x_97 : &fx.prefft_1x_92;
            }
            bank->prepare_slot(slot_ws.gray_u8, slot_ws.gray_f32, fft_ws);
            for (int c = 0; c < candidates; ++c) {
                acc_score += bank->match_template(static_cast<std::size_t>(c), fft_ws).score;
            }
            acc_score += baas::mean_bgr_channel_spread_dispatch(roi);
        }
        benchmark::DoNotOptimize(acc_score);
        benchmark::ClobberMemory();
        if (cold) {
            idx = (idx + 1u) % count;
        }
    }
}

// mode: 0=HalfGray_1Tmpl, 1=HalfGray_2Tmpl(active+r_inact), 2=HalfBGR_1Tmpl
void BM_S2_HalfOpenCv(benchmark::State& state)
{
    cv::setNumThreads(1);
    const int mode = static_cast<int>(state.range(0));
    const int candidates = static_cast<int>(state.range(1));
    const bool cold = state.range(2) != 0;
    const auto& fx = fixture();

    const auto& pool = fx.frames_all_miss;
    const std::size_t count = cold ? pool.size() : 1u;

    cv::Mat gray_full;
    cv::Mat slot_half;
    cv::Mat res;
    std::size_t idx = 0;

    for (auto _ : state) {
        const cv::Mat& frame = pool[idx];
        double acc = 0.0;
        for (int s = 0; s < kSlotCount; ++s) {
            const cv::Mat roi = frame(fx.slot_rects[s]);
            if (mode == 2) {
                cv::resize(roi, slot_half, cv::Size(46, 38), 0.0, 0.0, cv::INTER_AREA);
                for (int c = 0; c < candidates; ++c) {
                    cv::matchTemplate(slot_half, fx.assets[c].active_half_bgr, res, cv::TM_CCOEFF_NORMED);
                    double mv = 0.0;
                    cv::minMaxLoc(res, nullptr, &mv);
                    acc += mv;
                }
            } else {
                cv::cvtColor(roi, gray_full, cv::COLOR_BGR2GRAY);
                cv::resize(gray_full, slot_half, cv::Size(46, 38), 0.0, 0.0, cv::INTER_AREA);
                for (int c = 0; c < candidates; ++c) {
                    cv::matchTemplate(slot_half, fx.assets[c].active_half_gray, res, cv::TM_CCOEFF_NORMED);
                    double mv = 0.0;
                    cv::minMaxLoc(res, nullptr, &mv);
                    acc += mv;
                    if (mode == 1) {
                        cv::matchTemplate(slot_half, fx.assets[c].r_inactive_half_gray, res, cv::TM_CCOEFF_NORMED);
                        cv::minMaxLoc(res, nullptr, &mv);
                        acc += mv;
                    }
                }
                acc += baas::mean_bgr_channel_spread_dispatch(roi);
            }
        }
        benchmark::DoNotOptimize(acc);
        benchmark::ClobberMemory();
        if (cold) {
            idx = (idx + 1u) % count;
        }
    }
}

void BM_S2_CoarseToFine_Simd(benchmark::State& state)
{
    cv::setNumThreads(1);
    const int candidates = static_cast<int>(state.range(0)); // 6, 10, or 26
    const int scenario = static_cast<int>(state.range(1));   // 0=ActiveHit, 2=AllMiss
    const bool cold = state.range(2) != 0;
    const auto& fx = fixture();

    const auto& pool = select_pool(scenario);
    const std::size_t count = cold ? pool.size() : 1u;

    cv::Mat gray_full;
    cv::Mat gray_half;
    cv::Mat gray_quarter;
    baas::SlotPreparedGray ws_quarter;
    baas::SlotPreparedGray ws_half;
    std::size_t idx = 0;

    for (auto _ : state) {
        const cv::Mat& frame = pool[idx];
        float acc = 0.0f;
        for (int s = 0; s < kSlotCount; ++s) {
            const cv::Mat roi = frame(fx.slot_rects[s]);
            cv::cvtColor(roi, gray_full, cv::COLOR_BGR2GRAY);
            cv::resize(gray_full, gray_half, cv::Size(46, 38), 0.0, 0.0, cv::INTER_AREA);
            cv::resize(gray_half, gray_quarter, cv::Size(23, 19), 0.0, 0.0, cv::INTER_AREA);
            baas::prepare_slot_gray_from_u8(gray_quarter, ws_quarter);

            int best_c = 0;
            float best_coarse = -2.0f;
            for (int c = 0; c < candidates; ++c) {
                const auto r = baas::match_zncc_spatial_dispatch(ws_quarter, fx.assets[c].norm_quarter_active);
                if (r.score > best_coarse) {
                    best_coarse = r.score;
                    best_c = c;
                }
            }
            // Stage B: verify only Top-1 at 0.5x + active-state check
            baas::prepare_slot_gray_from_u8(gray_half, ws_half);
            const auto fine = baas::match_zncc_spatial_dispatch(ws_half, fx.assets[best_c].norm_half_active);
            const float spread = baas::mean_bgr_channel_spread_dispatch(roi);
            acc += fine.score + spread;
        }
        benchmark::DoNotOptimize(acc);
        benchmark::ClobberMemory();
        if (cold) {
            idx = (idx + 1u) % count;
        }
    }
}

void BM_S2_FrameDiffSkip(benchmark::State& state)
{
    cv::setNumThreads(1);
    const bool use_simd = state.range(0) != 0;
    const bool cold = state.range(1) != 0;
    const auto& fx = fixture();

    const auto& pool = fx.frames_active_hit;
    const std::size_t count = cold ? pool.size() : 1u;
    std::array<cv::Mat, kSlotCount> prev_slots;
    for (int s = 0; s < kSlotCount; ++s) {
        prev_slots[s] = pool[0](fx.slot_rects[s]).clone();
    }

    std::size_t idx = 0;
    for (auto _ : state) {
        const cv::Mat& frame = pool[idx];
        float diff_sum = 0.0f;
        for (int s = 0; s < kSlotCount; ++s) {
            const cv::Mat roi = frame(fx.slot_rects[s]);
            diff_sum += use_simd
                    ? baas::mean_abs_diff_u8_dispatch(roi, prev_slots[s])
                    : baas::mean_abs_diff_u8_scalar(roi, prev_slots[s]);
        }
        benchmark::DoNotOptimize(diff_sum);
        benchmark::ClobberMemory();
        if (cold) {
            idx = (idx + 1u) % count;
        }
    }
}

void register_benchmarks()
{
    // Stage 1: Single-Factor Ablation
    attach_percentiles(benchmark::RegisterBenchmark("BM_S1_Resolution", BM_S1_Resolution))
            ->ArgsProduct({{100, 75, 50, 25}, {0, 1}})
            ->Unit(benchmark::kMicrosecond);

    attach_percentiles(benchmark::RegisterBenchmark("BM_S1_DftBucket", BM_S1_DftBucket))
            ->ArgsProduct({{92, 96, 97, 100, 108, 128}, {0, 1}})
            ->Unit(benchmark::kMicrosecond);

    attach_percentiles(benchmark::RegisterBenchmark(
            "BM_S1_TemplateSize_OpenCvVsSpatial", BM_S1_TemplateSize_OpenCvVsSpatial))
            ->ArgsProduct({{0, 1, 2, 3}, {0, 1}})
            ->Unit(benchmark::kMicrosecond);

    attach_percentiles(benchmark::RegisterBenchmark("BM_S1_MatchMethod", BM_S1_MatchMethod))
            ->ArgsProduct({{0, 1, 2}, {0, 1}})
            ->Unit(benchmark::kMicrosecond);

    attach_percentiles(benchmark::RegisterBenchmark("BM_S1_MemoryLayout_BGR", BM_S1_MemoryLayout_BGR))
            ->Arg(0)->Arg(1)->Arg(2)
            ->Unit(benchmark::kMicrosecond);

    attach_percentiles(benchmark::RegisterBenchmark("BM_S1_OpenCvThreads_BGR97_1T", BM_S1_OpenCvThreads_BGR97))
            ->Arg(0)->Arg(1)
            ->Unit(benchmark::kMicrosecond);

    attach_percentiles(benchmark::RegisterBenchmark("BM_S1_OpenCvThreads_BGR97_4T", BM_S1_OpenCvThreads_BGR97))
            ->Arg(0)->Arg(1)
            ->Threads(4)
            ->UseRealTime()
            ->Unit(benchmark::kMicrosecond);

    attach_percentiles(benchmark::RegisterBenchmark("BM_S1_RealSkillNameUpdater", BM_S1_RealSkillNameUpdater))
            ->ArgsProduct({{0, 1, 2, 3}, {0, 1}})
            ->Unit(benchmark::kMillisecond);

    // Stage 2: Efficient Alternative Algorithms (3-slot end-to-end)
    // Scalar vs SIMD128 vs AVX2 at 1.0x and 0.5x (6-skill ALL_MISS Hot/Cold)
    attach_percentiles(benchmark::RegisterBenchmark("BM_S2_SpatialZncc", BM_S2_SpatialZncc))
            ->ArgsProduct({{0, 1, 2}, {0, 1}, {6}, {0, 1}})
            ->Unit(benchmark::kMillisecond);

    // AVX2 0.5x tight window (+-3px) for 6 skills & full/tight window for 10 skills (Hot/Cold)
    attach_percentiles(benchmark::RegisterBenchmark("BM_S2_SpatialZncc", BM_S2_SpatialZncc))
            ->ArgsProduct({{2}, {2}, {6}, {0, 1}})
            ->Unit(benchmark::kMillisecond);
    attach_percentiles(benchmark::RegisterBenchmark("BM_S2_SpatialZncc", BM_S2_SpatialZncc))
            ->ArgsProduct({{2}, {1, 2}, {10}, {0, 1}})
            ->Unit(benchmark::kMillisecond);

    attach_percentiles(benchmark::RegisterBenchmark("BM_S2_PreFft", BM_S2_PreFft))
            ->ArgsProduct({{0, 1}, {6, 10}, {0, 1}})
            ->Unit(benchmark::kMillisecond);

    attach_percentiles(benchmark::RegisterBenchmark("BM_S2_HalfOpenCv", BM_S2_HalfOpenCv))
            ->ArgsProduct({{0, 1, 2}, {6, 10}, {0, 1}})
            ->Unit(benchmark::kMillisecond);

    attach_percentiles(benchmark::RegisterBenchmark("BM_S2_CoarseToFine_Simd", BM_S2_CoarseToFine_Simd))
            ->ArgsProduct({{6, 10, 26}, {0, 2}, {0, 1}})
            ->Unit(benchmark::kMillisecond);

    attach_percentiles(benchmark::RegisterBenchmark("BM_S2_FrameDiffSkip", BM_S2_FrameDiffSkip))
            ->ArgsProduct({{0, 1}, {0, 1}})
            ->Unit(benchmark::kMicrosecond);
}

BenchmarkOptions parse_custom_args(int& argc, char** argv)
{
    BenchmarkOptions opts;
    std::vector<char*> remaining;
    remaining.reserve(static_cast<std::size_t>(argc));
    remaining.push_back(argv[0]);

    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg.rfind("--resource_root=", 0) == 0) {
            opts.project_root = arg.substr(16);
        } else if (arg.rfind("--screenshot_dir=", 0) == 0) {
            opts.screenshot_dir = arg.substr(17);
        } else if (arg.rfind("--pin_core=", 0) == 0) {
            opts.pin_core = std::stoi(arg.substr(11));
        } else {
            remaining.push_back(argv[i]);
        }
    }

    argc = static_cast<int>(remaining.size());
    for (int i = 0; i < argc; ++i) {
        argv[i] = remaining[static_cast<std::size_t>(i)];
    }

    if (opts.project_root.empty()) {
        opts.project_root = detect_project_root(argv[0]);
    }
    return opts;
}

} // namespace

int main(int argc, char** argv)
{
    try {
        const BenchmarkOptions opts = parse_custom_args(argc, argv);

#ifdef _WIN32
        if (opts.pin_core.has_value()) {
            const DWORD_PTR mask = static_cast<DWORD_PTR>(1ULL << opts.pin_core.value());
            SetThreadAffinityMask(GetCurrentThread(), mask);
            std::cout << "[Affinity] Pinned main thread to logical core " << opts.pin_core.value()
                      << " (current processor=" << GetCurrentProcessorNumber() << ")\n";
        }
#endif

        std::cout << "=== BAAS SkillNameUpdater Benchmark Runtime Info ===\n"
                  << "OpenCV version:     " << CV_VERSION << "\n"
                  << "useOptimized(SIMD): " << (cv::useOptimized() ? "ON" : "OFF") << "\n"
                  << "CPU features:       " << cv::getCPUFeaturesLine() << "\n"
                  << "Default CV threads: " << cv::getNumThreads() << "\n"
                  << "Runtime AVX2+FMA:   " << (baas::runtime_has_avx2_fma() ? "YES" : "NO") << "\n"
                  << "Project root:       " << opts.project_root.string() << "\n\n";

        init_fixture(opts);
        cv::setNumThreads(1);
        verify_simd_and_prefft_equivalence();
        verify_accuracy_matrix();

        register_benchmarks();
        benchmark::Initialize(&argc, argv);
        if (benchmark::ReportUnrecognizedArguments(argc, argv)) {
            return 1;
        }
        benchmark::RunSpecifiedBenchmarks();
        benchmark::Shutdown();
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "baas_skill_name_benchmark failed: " << e.what() << "\n";
        return 1;
    }
}
