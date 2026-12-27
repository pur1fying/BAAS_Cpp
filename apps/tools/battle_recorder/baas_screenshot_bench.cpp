#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <memory>
#include <numeric>
#include <sstream>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>
#include <opencv2/core.hpp>

#include "BAASGlobals.h"
#include "BAAS_version.h"
#include "TimelineJournal.h"
#include "config/BAASStaticConfig.h"
#include "config/GameServer.h"
#include "device/BAASConnection.h"
#include "device/screenshot/BAASPacedFrameStream.h"
#include "device/screenshot/BAASScreenshot.h"
#include "log/BAASLogSystem.h"
#include "utils/BAASSystemUtil.h"

namespace {

struct BenchCliOptions {
    std::filesystem::path resource_root;
    std::string serial = "auto";
    std::string package_name = "auto";
    std::string emulator_dir;
    std::string server = "auto";
    std::string language = "auto";
    std::vector<std::string> methods = {"nemu"};
    std::vector<double> fps_list = {10.0, 20.0, 30.0};
    double ceiling_sec = 10.0;
    double paced_sec = 20.0;
    std::int32_t spin_tail_us = 1500;
    std::filesystem::path out_json;
    bool show_help = false;
};

[[nodiscard]] std::vector<std::string> split_csv(const std::string& raw)
{
    std::vector<std::string> items;
    std::stringstream ss(raw);
    std::string token;
    while (std::getline(ss, token, ',')) {
        if (!token.empty()) {
            items.push_back(token);
        }
    }
    return items;
}

[[nodiscard]] std::filesystem::path detect_resource_root(const std::filesystem::path& exe_path)
{
    const std::vector<std::filesystem::path> starts = {
        std::filesystem::current_path(),
        exe_path.parent_path()
    };
    for (auto cur : starts) {
        for (int depth = 0; depth < 8 && !cur.empty(); ++depth) {
            if (std::filesystem::exists(cur / "resource" / "static.json")) {
                return cur;
            }
            cur = cur.parent_path();
        }
    }
    return std::filesystem::current_path();
}

[[nodiscard]] double compute_percentile(std::vector<double> values, double p)
{
    if (values.empty()) {
        return 0.0;
    }
    std::sort(values.begin(), values.end());
    const std::size_t idx = (std::min)(
            values.size() - 1,
            static_cast<std::size_t>(std::floor(static_cast<double>(values.size() - 1) * p))
    );
    return values[idx];
}

[[nodiscard]] double compute_mean(const std::vector<double>& values)
{
    if (values.empty()) {
        return 0.0;
    }
    const double sum = std::accumulate(values.begin(), values.end(), 0.0);
    return sum / static_cast<double>(values.size());
}

void print_usage()
{
    std::cout
            << "Usage: baas_screenshot_bench [options]\n"
            << "  --resource-root <path>   BAAS_Cpp root containing resource/static.json\n"
            << "  --serial <addr>          Device serial (default: auto)\n"
            << "  --package <name>         Android package name (default: auto)\n"
            << "  --emulator-dir <path>    Emulator installation folder (e.g. MuMu nx_main)\n"
            << "  --server <name>          Server (CN|JP|Global|auto)\n"
            << "  --language <lang>        Language (zh-cn|ja-jp|en-us|auto)\n"
            << "  --methods <csv>          Screenshot methods to test (default: nemu)\n"
            << "  --fps-list <csv>         Target FPS list for paced tests (default: 10,20,30)\n"
            << "  --ceiling-sec <sec>      Unthrottled ceiling duration per method (default: 10)\n"
            << "  --paced-sec <sec>        Paced stability duration per FPS (default: 20)\n"
            << "  --spin-tail-us <us>      High-res timer spin tail in microseconds (default: 1500)\n"
            << "  --out <json_path>        Optional JSON report output path\n"
            << "  --help                   Show this help message\n";
}

[[nodiscard]] bool parse_args(
        int argc,
        char** argv,
        BenchCliOptions& opts
)
{
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        auto require_value = [&](std::string& dst) -> bool {
            if (i + 1 >= argc) {
                std::cerr << "Missing value for option: " << arg << "\n";
                return false;
            }
            dst = argv[++i];
            return true;
        };

        std::string val;
        if (arg == "--help" || arg == "-h") {
            opts.show_help = true;
            return true;
        }
        if (arg == "--resource-root") {
            if (!require_value(val)) {
                return false;
            }
            opts.resource_root = val;
        } else if (arg == "--serial") {
            if (!require_value(opts.serial)) {
                return false;
            }
        } else if (arg == "--package") {
            if (!require_value(opts.package_name)) {
                return false;
            }
        } else if (arg == "--emulator-dir") {
            if (!require_value(opts.emulator_dir)) {
                return false;
            }
        } else if (arg == "--server") {
            if (!require_value(opts.server)) {
                return false;
            }
        } else if (arg == "--language") {
            if (!require_value(opts.language)) {
                return false;
            }
        } else if (arg == "--methods") {
            if (!require_value(val)) {
                return false;
            }
            opts.methods = split_csv(val);
        } else if (arg == "--fps-list") {
            if (!require_value(val)) {
                return false;
            }
            opts.fps_list.clear();
            for (const auto& s : split_csv(val)) {
                opts.fps_list.push_back(std::stod(s));
            }
        } else if (arg == "--ceiling-sec") {
            if (!require_value(val)) {
                return false;
            }
            opts.ceiling_sec = std::stod(val);
        } else if (arg == "--paced-sec") {
            if (!require_value(val)) {
                return false;
            }
            opts.paced_sec = std::stod(val);
        } else if (arg == "--spin-tail-us") {
            if (!require_value(val)) {
                return false;
            }
            opts.spin_tail_us = std::stoi(val);
        } else if (arg == "--out") {
            if (!require_value(val)) {
                return false;
            }
            opts.out_json = val;
        } else {
            std::cerr << "Unknown option: " << arg << "\n";
            return false;
        }
    }
    return true;
}

[[nodiscard]] nlohmann::json run_stream_phase(
        baas::BAASScreenshot& screenshot,
        double target_fps,
        double duration_sec,
        std::int32_t spin_tail_us,
        baas::ScreenshotFrame& out_sample_frame
)
{
    baas::PacedFrameStreamConfig cfg;
    cfg.target_fps = target_fps;
    cfg.queue_capacity = 64;
    cfg.native_pool_capacity = 32;
    cfg.spin_tail_us = spin_tail_us;
    cfg.detect_exact_duplicate = true;
    cfg.latest_only = false;

    baas::BAASPacedFrameStream stream(screenshot, cfg);

    std::vector<double> cap_ms;
    std::vector<double> dt_ms;
    std::vector<double> abs_jitter_ms;
    cap_ms.reserve(static_cast<std::size_t>(duration_sec * (target_fps > 0.0 ? target_fps : 300.0)) + 64);

    std::uint64_t frame_count = 0;
    std::uint64_t dup_count = 0;
    std::uint64_t dropped_slots = 0;
    std::int64_t first_start_us = 0;
    std::int64_t prev_start_us = 0;
    int width = 0;
    int height = 0;

    const auto start_tp = std::chrono::steady_clock::now();
    const auto limit = std::chrono::duration_cast<std::chrono::steady_clock::duration>(
            std::chrono::duration<double>(duration_sec)
    );

    stream.start();
    while (std::chrono::steady_clock::now() - start_tp < limit) {
        baas::PacedFrame pf;
        if (!stream.pop_frame(pf, std::chrono::milliseconds(50))) {
            if (!stream.is_running()) {
                break;
            }
            continue;
        }
        if (frame_count == 0) {
            first_start_us = pf.capture_start_us;
            width = pf.frame.native_width();
            height = pf.frame.native_height();
            out_sample_frame = pf.frame;
        } else {
            dt_ms.push_back(static_cast<double>(pf.capture_start_us - prev_start_us) / 1000.0);
        }
        prev_start_us = pf.capture_start_us;
        cap_ms.push_back(static_cast<double>(pf.capture_done_us - pf.capture_start_us) / 1000.0);
        abs_jitter_ms.push_back(std::abs(static_cast<double>(pf.jitter_us)) / 1000.0);
        if (pf.duplicate_of_prev) {
            ++dup_count;
        }
        dropped_slots += pf.dropped_before;
        ++frame_count;
    }
    stream.stop();

    const baas::PacedStreamStats st = stream.stats();
    const double span_sec = frame_count >= 2
            ? static_cast<double>(prev_start_us - first_start_us) / 1e6
            : duration_sec;
    const double actual_fps = (frame_count >= 2 && span_sec > 0.0)
            ? static_cast<double>(frame_count - 1) / span_sec
            : 0.0;
    const double dup_rate = frame_count > 0
            ? static_cast<double>(dup_count) / static_cast<double>(frame_count)
            : 0.0;
    const double effective_new_fps = actual_fps * (1.0 - dup_rate);
    const std::uint64_t total_slots = frame_count + dropped_slots;
    const double miss_rate = total_slots > 0
            ? static_cast<double>(dropped_slots) / static_cast<double>(total_slots)
            : 0.0;

    return nlohmann::json{
        {"target_fps", target_fps},
        {"duration_sec", duration_sec},
        {"resolution", {width, height}},
        {"frames", frame_count},
        {"actual_fps", actual_fps},
        {"effective_new_fps", effective_new_fps},
        {"duplicate_frames", dup_count},
        {"duplicate_rate", dup_rate},
        {"dropped_slots", dropped_slots},
        {"queue_overflow_drops", st.queue_overflow_drops},
        {"deadline_miss_rate", miss_rate},
        {"capture_ms", {
            {"mean", compute_mean(cap_ms)},
            {"p50", compute_percentile(cap_ms, 0.50)},
            {"p95", compute_percentile(cap_ms, 0.95)},
            {"p99", compute_percentile(cap_ms, 0.99)},
            {"max", compute_percentile(cap_ms, 1.00)}
        }},
        {"dt_ms", {
            {"mean", compute_mean(dt_ms)},
            {"p50", compute_percentile(dt_ms, 0.50)},
            {"p95", compute_percentile(dt_ms, 0.95)},
            {"p99", compute_percentile(dt_ms, 0.99)},
            {"max", compute_percentile(dt_ms, 1.00)}
        }},
        {"abs_jitter_ms", {
            {"p50", compute_percentile(abs_jitter_ms, 0.50)},
            {"p95", compute_percentile(abs_jitter_ms, 0.95)},
            {"p99", compute_percentile(abs_jitter_ms, 0.99)},
            {"max", compute_percentile(abs_jitter_ms, 1.00)}
        }},
        {"last_error", st.last_error}
    };
}

} // namespace

int main(int argc, char** argv)
{
    try {
        BenchCliOptions opts;
        if (!parse_args(argc, argv, opts)) {
            print_usage();
            return 2;
        }
        if (opts.show_help) {
            print_usage();
            return 0;
        }

        if (opts.resource_root.empty()) {
            opts.resource_root = detect_resource_root(std::filesystem::path(argv[0]));
        }

        baas::BAASLogConfig log_cfg;
        log_cfg.mode = baas::BAASLogMode::STDERR_ONLY;
        log_cfg.stderr_format = baas::BAASLogFormat::TEXT;
        log_cfg.role = "screenshot_bench";
        baas::BAASLogSystemGuard log_guard(log_cfg);

        baas::BAASSystemUtil::initWinsock();
        baas::init_path(opts.resource_root);
        baas::static_config = baas::BAASStaticConfig::getStaticConfig();
        baas::GameServer::init();

        baas::DeviceConnectConfig conn_cfg;
        conn_cfg.serial = opts.serial;
        conn_cfg.package_name = opts.package_name;
        conn_cfg.server = opts.server;
        conn_cfg.language = opts.language;
        conn_cfg.emulator_folder_path = opts.emulator_dir;

        baas::BAASConnection conn(conn_cfg);

        nlohmann::json report = {
            {"tool", "baas_screenshot_bench"},
            {"git_commit", GIT_HASH},
            {"serial", conn.resolved_info().serial},
            {"server", conn.get_server()},
            {"language", conn.get_language()},
            {"methods", nlohmann::json::array()}
        };

        baas::ScreenshotFrame reference_lossless;

        std::cout << std::fixed << std::setprecision(2);
        std::cout << "\nMethod     | Mode       | ActualFPS | NewFPS | CapP50  | CapP95  | JitterP95 | Dup%   | Miss%\n";
        std::cout << "-----------+------------+-----------+--------+---------+---------+-----------+--------+-------\n";

        for (const std::string& method : opts.methods) {
            baas::BAASScreenshot screenshot(method, &conn, 0.0);
            screenshot.init();

            nlohmann::json method_entry = {
                {"method", method},
                {"is_lossy", screenshot.is_lossy()},
                {"phases", nlohmann::json::array()}
            };

            baas::ScreenshotFrame sample_frame;

            auto print_row = [&](const std::string& mode_label, const nlohmann::json& p) {
                std::cout << std::left << std::setw(10) << method << " | "
                          << std::setw(10) << mode_label << " | "
                          << std::right << std::setw(9) << p["actual_fps"].get<double>() << " | "
                          << std::setw(6) << p["effective_new_fps"].get<double>() << " | "
                          << std::setw(6) << p["capture_ms"]["p50"].get<double>() << "m | "
                          << std::setw(6) << p["capture_ms"]["p95"].get<double>() << "m | "
                          << std::setw(8) << p["abs_jitter_ms"]["p95"].get<double>() << "m | "
                          << std::setw(5) << (p["duplicate_rate"].get<double>() * 100.0) << "% | "
                          << std::setw(5) << (p["deadline_miss_rate"].get<double>() * 100.0) << "%\n";
            };

            if (opts.ceiling_sec > 0.0) {
                const nlohmann::json res = run_stream_phase(
                        screenshot,
                        0.0,
                        opts.ceiling_sec,
                        opts.spin_tail_us,
                        sample_frame
                );
                print_row("ceiling", res);
                method_entry["phases"].push_back(res);
            }

            for (const double fps : opts.fps_list) {
                if (opts.paced_sec <= 0.0) {
                    continue;
                }
                const nlohmann::json res = run_stream_phase(
                        screenshot,
                        fps,
                        opts.paced_sec,
                        opts.spin_tail_us,
                        sample_frame
                );
                print_row(std::to_string(static_cast<int>(std::llround(fps))) + "fps", res);
                method_entry["phases"].push_back(res);
            }

            if (!screenshot.is_lossy() && reference_lossless.empty() && !sample_frame.empty()) {
                reference_lossless = sample_frame;
            } else if (!reference_lossless.empty() &&
                       !sample_frame.empty() &&
                       reference_lossless.native().size() == sample_frame.native().size() &&
                       reference_lossless.native().type() == sample_frame.native().type()) {
                cv::Mat diff;
                cv::absdiff(reference_lossless.native(), sample_frame.native(), diff);
                const cv::Scalar mean_s = cv::mean(diff);
                const double mae = (mean_s[0] + mean_s[1] + mean_s[2]) / 3.0;
                double min_v = 0.0;
                double max_v = 0.0;
                cv::minMaxLoc(diff.reshape(1), &min_v, &max_v);
                method_entry["vs_reference_sample"] = {
                    {"mae_rgb", mae},
                    {"max_abs_diff", max_v}
                };
            }

            screenshot.exit();
            report["methods"].push_back(std::move(method_entry));
        }

        if (!opts.out_json.empty()) {
            baas::TimelineJournal::write_json_atomic(opts.out_json, report);
            std::cout << "\nSaved JSON report to: " << opts.out_json.string() << "\n";
        }
        return 0;
    } catch (const std::exception& ex) {
        std::cerr << "baas_screenshot_bench error: " << ex.what() << "\n";
        return 1;
    }
}
