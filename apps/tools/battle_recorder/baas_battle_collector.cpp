#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <conio.h>
#include <windows.h>
#endif

#include <nlohmann/json.hpp>

#include "BAASGlobals.h"
#include "BAAS_version.h"
#include "BattleFrameRecorder.h"
#ifdef BAAS_ENABLE_MCAP_RECORDER
#include "McapDatasetTools.h"
#endif
#include "config/BAASStaticConfig.h"
#include "config/GameServer.h"
#include "device/BAASConnection.h"
#include "device/screenshot/BAASScreenshot.h"
#include "log/BAASLogSystem.h"
#include "utils/BAASSystemUtil.h"

namespace {

std::atomic<bool> g_stop_signal{false};

#ifdef _WIN32
BOOL WINAPI console_ctrl_handler(DWORD ctrl_type)
{
    if (ctrl_type == CTRL_C_EVENT ||
        ctrl_type == CTRL_BREAK_EVENT ||
        ctrl_type == CTRL_CLOSE_EVENT) {
        g_stop_signal.store(true, std::memory_order_release);
        return TRUE;
    }
    return FALSE;
}
#endif

void posix_signal_handler(int)
{
    g_stop_signal.store(true, std::memory_order_release);
}

struct CollectorCliOptions {
    std::filesystem::path resource_root;
    std::filesystem::path preset_path;
    std::filesystem::path recover_sample_dir;
    std::filesystem::path pack_png_sample_dir;
    std::filesystem::path pack_output_dir;
    std::string serial = "auto";
    std::string package_name = "auto";
    std::string emulator_dir;
    baas::BattleRecordConfig record_cfg;
    int still_burst = 1;
    bool show_help = false;

    CollectorCliOptions()
    {
#ifdef BAAS_ENABLE_MCAP_RECORDER
        record_cfg.storage_format = baas::StorageFormat::MCAP;
#else
        record_cfg.storage_format = baas::StorageFormat::PNG;
#endif
    }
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

[[nodiscard]] baas::RecordMode parse_mode(const std::string& raw)
{
    if (raw == "session") {
        return baas::RecordMode::SESSION;
    }
    if (raw == "ring_clip") {
        return baas::RecordMode::RING_CLIP;
    }
    if (raw == "still") {
        return baas::RecordMode::STILL;
    }
    throw std::invalid_argument("Unsupported --mode: " + raw + " (expected session|ring_clip|still)");
}

[[nodiscard]] baas::StorageFormat parse_storage_format(const std::string& raw)
{
    if (raw == "mcap") {
        return baas::StorageFormat::MCAP;
    }
    if (raw == "png") {
        return baas::StorageFormat::PNG;
    }
    throw std::invalid_argument("Unsupported --storage: " + raw + " (expected mcap|png)");
}

void apply_preset_json(
        const std::filesystem::path& preset_path,
        CollectorCliOptions& opts
)
{
    std::ifstream ifs(preset_path, std::ios::binary);
    if (!ifs.is_open()) {
        throw std::runtime_error("Failed to open preset JSON: " + preset_path.string());
    }
    const nlohmann::json j = nlohmann::json::parse(ifs);
    if (j.contains("dataset_root")) {
        opts.record_cfg.dataset_root = j["dataset_root"].get<std::string>();
    }
    if (j.contains("serial")) {
        opts.serial = j["serial"].get<std::string>();
    }
    if (j.contains("package")) {
        opts.package_name = j["package"].get<std::string>();
    }
    if (j.contains("emulator_dir")) {
        opts.emulator_dir = j["emulator_dir"].get<std::string>();
    }
    if (j.contains("method")) {
        opts.record_cfg.screenshot_method = j["method"].get<std::string>();
    }
    if (j.contains("emulator")) {
        opts.record_cfg.emulator = j["emulator"].get<std::string>();
    }
    if (j.contains("server")) {
        opts.record_cfg.server = j["server"].get<std::string>();
    }
    if (j.contains("language")) {
        opts.record_cfg.language = j["language"].get<std::string>();
    }
    if (j.contains("mode")) {
        opts.record_cfg.mode = parse_mode(j["mode"].get<std::string>());
    }
    if (j.contains("storage")) {
        opts.record_cfg.storage_format = parse_storage_format(j["storage"].get<std::string>());
    }
    if (j.contains("fps")) {
        opts.record_cfg.target_fps = j["fps"].get<double>();
    }
    if (j.contains("duration")) {
        opts.record_cfg.duration_sec = j["duration"].get<double>();
    }
    if (j.contains("pre_sec")) {
        opts.record_cfg.ring_pre_sec = j["pre_sec"].get<double>();
    }
    if (j.contains("post_sec")) {
        opts.record_cfg.ring_post_sec = j["post_sec"].get<double>();
    }
    if (j.contains("dedup_exact")) {
        opts.record_cfg.dedup_exact = j["dedup_exact"].get<bool>();
    }
    if (j.contains("png_compression")) {
        opts.record_cfg.png_compression = j["png_compression"].get<int>();
    }
    if (j.contains("writer_threads")) {
        opts.record_cfg.writer_threads = j["writer_threads"].get<std::size_t>();
    }
    if (j.contains("max_buffer_mb")) {
        opts.record_cfg.max_buffer_mb = j["max_buffer_mb"].get<std::size_t>();
    }
    if (j.contains("battle_type")) {
        opts.record_cfg.battle_type = j["battle_type"].get<std::string>();
    }
    if (j.contains("slot_count")) {
        opts.record_cfg.slot_count = j["slot_count"].get<int>();
    }
    if (j.contains("max_cost")) {
        opts.record_cfg.max_cost = j["max_cost"].get<double>();
    }
    if (j.contains("boss")) {
        opts.record_cfg.boss = j["boss"].get<std::string>();
    }
    if (j.contains("quality")) {
        opts.record_cfg.graphics_quality = j["quality"].get<std::string>();
    }
    if (j.contains("bloom")) {
        opts.record_cfg.graphics_bloom = j["bloom"].get<bool>();
    }
    if (j.contains("game_fps")) {
        opts.record_cfg.game_fps = j["game_fps"].get<int>();
    }
    if (j.contains("formation") && j["formation"].is_array()) {
        opts.record_cfg.formation = j["formation"].get<std::vector<std::string>>();
    }
    if (j.contains("tags") && j["tags"].is_array()) {
        opts.record_cfg.scene_tags = j["tags"].get<std::vector<std::string>>();
    }
}

void print_usage()
{
    std::cout
            << "Usage: baas_battle_collector [options]\n"
            << "  --preset <json>           Load default options from JSON preset\n"
            << "  --resource-root <path>    BAAS_Cpp root containing resource/static.json\n"
            << "  --dataset-root <path>     Output dataset root (e.g. D:\\github\\datasets\\baas_autofight_v2)\n"
            << "  --sample-id <id>          Explicit sample ID (auto-generated if omitted)\n"
            << "  --serial <addr>           Device serial (default: auto)\n"
            << "  --package <name>          Android package name (default: auto)\n"
            << "  --emulator-dir <path>     Emulator install path (e.g. MuMu nx_main)\n"
            << "  --emulator <name>         Emulator label for metadata (default: mumu)\n"
            << "  --method <name>           Screenshot method: nemu|ldopengl|adb|scrcpy (default: nemu)\n"
            << "  --server <name>           Server (CN|JP|Global|auto)\n"
            << "  --language <lang>         Language (zh-cn|ja-jp|en-us|zh-tw|ko-kr|auto)\n"
            << "  --mode <mode>             session | ring_clip | still (default: session)\n"
            << "  --storage <mcap|png>      Storage backend: mcap (ROS 2 MCAP+Protobuf, default) | png\n"
            << "  --fps <double>            Target FPS (presets: 10, 20, 30; default: 30)\n"
            << "  --duration <sec>          Session auto-stop duration in seconds (0 = manual)\n"
            << "  --pre-sec <sec>           ring_clip lookback seconds (default: 5)\n"
            << "  --post-sec <sec>          ring_clip post-trigger seconds (default: 3)\n"
            << "  --still-burst <n>         Frames per snap in still mode (default: 1)\n"
            << "  --dedup-exact             Deduplicate byte-identical consecutive frames (default)\n"
            << "  --no-dedup-exact          Write every captured frame as an independent PNG\n"
            << "  --png-compression <0..9>  OpenCV PNG compression level (default: 1)\n"
            << "  --writer-threads <n>      Async PNG writer thread count (default: 4)\n"
            << "  --max-buffer-mb <mb>      Hard RAM cap for writer queue in MiB (default: 1024)\n"
            << "  --battle-type <type>      normal | infinite_assault (default: normal)\n"
            << "  --slot-count <3|5>        Skill slot count metadata (default: 3)\n"
            << "  --max-cost <double>       Max cost metadata (default: 10.0)\n"
            << "  --boss <name>             Boss name metadata\n"
            << "  --quality <level>         In-game graphics quality metadata\n"
            << "  --bloom <0|1>             In-game bloom setting metadata\n"
            << "  --game-fps <int>          In-game FPS setting metadata (default: 60)\n"
            << "  --formation <csv>         Comma-separated student names\n"
            << "  --tags <csv>              Comma-separated scene tags\n"
            << "  --recover <sample_dir>    Recover an interrupted sample from timeline.journal\n"
            << "  --pack-png-sample <dir>   Offline pack a legacy PNG+NPY sample dir into MCAP + metadata.yaml\n"
            << "  --output-dir <dir>        Target sample dir for --pack-png-sample (defaults to input dir)\n"
            << "  --help                    Show this help message\n"
            << "\nConsole Controls (pure CLI, no global hotkeys):\n"
            << "  [m] mark manual flag   [c] trigger ring_clip   [s] capture still\n"
            << "  [p] pause/resume       [i] print status        [q] / Ctrl+C seal and exit\n";
}

[[nodiscard]] bool parse_args(
        int argc,
        char** argv,
        CollectorCliOptions& opts
)
{
    // First pass: apply --preset if present so explicit CLI flags always override it.
    for (int i = 1; i < argc; ++i) {
        if (std::string(argv[i]) == "--preset" && i + 1 < argc) {
            opts.preset_path = argv[i + 1];
            apply_preset_json(opts.preset_path, opts);
            break;
        }
    }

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
        if (arg == "--preset") {
            if (!require_value(val)) {
                return false;
            }
        } else if (arg == "--resource-root") {
            if (!require_value(val)) {
                return false;
            }
            opts.resource_root = val;
        } else if (arg == "--dataset-root") {
            if (!require_value(val)) {
                return false;
            }
            opts.record_cfg.dataset_root = val;
        } else if (arg == "--sample-id") {
            if (!require_value(opts.record_cfg.sample_id)) {
                return false;
            }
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
        } else if (arg == "--emulator") {
            if (!require_value(opts.record_cfg.emulator)) {
                return false;
            }
        } else if (arg == "--method") {
            if (!require_value(opts.record_cfg.screenshot_method)) {
                return false;
            }
        } else if (arg == "--server") {
            if (!require_value(opts.record_cfg.server)) {
                return false;
            }
        } else if (arg == "--language") {
            if (!require_value(opts.record_cfg.language)) {
                return false;
            }
        } else if (arg == "--mode") {
            if (!require_value(val)) {
                return false;
            }
            opts.record_cfg.mode = parse_mode(val);
        } else if (arg == "--storage") {
            if (!require_value(val)) {
                return false;
            }
            opts.record_cfg.storage_format = parse_storage_format(val);
        } else if (arg == "--fps") {
            if (!require_value(val)) {
                return false;
            }
            opts.record_cfg.target_fps = std::stod(val);
        } else if (arg == "--duration") {
            if (!require_value(val)) {
                return false;
            }
            opts.record_cfg.duration_sec = std::stod(val);
        } else if (arg == "--pre-sec") {
            if (!require_value(val)) {
                return false;
            }
            opts.record_cfg.ring_pre_sec = std::stod(val);
        } else if (arg == "--post-sec") {
            if (!require_value(val)) {
                return false;
            }
            opts.record_cfg.ring_post_sec = std::stod(val);
        } else if (arg == "--still-burst") {
            if (!require_value(val)) {
                return false;
            }
            opts.still_burst = std::stoi(val);
        } else if (arg == "--dedup-exact") {
            opts.record_cfg.dedup_exact = true;
        } else if (arg == "--no-dedup-exact") {
            opts.record_cfg.dedup_exact = false;
        } else if (arg == "--png-compression") {
            if (!require_value(val)) {
                return false;
            }
            opts.record_cfg.png_compression = std::stoi(val);
        } else if (arg == "--writer-threads") {
            if (!require_value(val)) {
                return false;
            }
            opts.record_cfg.writer_threads = static_cast<std::size_t>(std::stoull(val));
        } else if (arg == "--max-buffer-mb") {
            if (!require_value(val)) {
                return false;
            }
            opts.record_cfg.max_buffer_mb = static_cast<std::size_t>(std::stoull(val));
        } else if (arg == "--battle-type") {
            if (!require_value(opts.record_cfg.battle_type)) {
                return false;
            }
        } else if (arg == "--slot-count") {
            if (!require_value(val)) {
                return false;
            }
            opts.record_cfg.slot_count = std::stoi(val);
        } else if (arg == "--max-cost") {
            if (!require_value(val)) {
                return false;
            }
            opts.record_cfg.max_cost = std::stod(val);
        } else if (arg == "--boss") {
            if (!require_value(opts.record_cfg.boss)) {
                return false;
            }
        } else if (arg == "--quality") {
            if (!require_value(opts.record_cfg.graphics_quality)) {
                return false;
            }
        } else if (arg == "--bloom") {
            if (!require_value(val)) {
                return false;
            }
            opts.record_cfg.graphics_bloom = (val == "1" || val == "true");
        } else if (arg == "--game-fps") {
            if (!require_value(val)) {
                return false;
            }
            opts.record_cfg.game_fps = std::stoi(val);
        } else if (arg == "--formation") {
            if (!require_value(val)) {
                return false;
            }
            opts.record_cfg.formation = split_csv(val);
        } else if (arg == "--tags") {
            if (!require_value(val)) {
                return false;
            }
            opts.record_cfg.scene_tags = split_csv(val);
        } else if (arg == "--recover") {
            if (!require_value(val)) {
                return false;
            }
            opts.recover_sample_dir = val;
        } else if (arg == "--pack-png-sample") {
            if (!require_value(val)) {
                return false;
            }
            opts.pack_png_sample_dir = val;
        } else if (arg == "--output-dir") {
            if (!require_value(val)) {
                return false;
            }
            opts.pack_output_dir = val;
        } else {
            std::cerr << "Unknown option: " << arg << "\n";
            return false;
        }
    }
    return true;
}

void print_live_status(const baas::RecorderLiveStatus& st)
{
    const double dup_pct = st.total_ticks > 0
            ? (100.0 * static_cast<double>(st.duplicate_ticks) / static_cast<double>(st.total_ticks))
            : 0.0;
    const double queue_mb = static_cast<double>(st.in_flight_bytes) / (1024.0 * 1024.0);
    std::cout << std::fixed << std::setprecision(2)
              << "[collector] ticks=" << st.total_ticks
              << " unique=" << st.unique_png_enqueued
              << " written=" << st.unique_png_written
              << " dup=" << dup_pct << "%"
              << " cap=" << st.last_capture_ms << "ms"
              << " jit=" << st.last_jitter_ms << "ms"
              << " q=" << st.queued_png_frames << " (" << queue_mb << " MiB)"
              << " drop_pace=" << st.pacing_dropped_slots
              << " drop_wr=" << st.writer_dropped_frames
              << " clips=" << st.clips_saved
              << (st.paused ? " [PAUSED]" : "")
              << "\n";
}

void print_final_summaries(const std::vector<baas::FinalizedSampleSummary>& summaries)
{
    std::cout << std::fixed << std::setprecision(2);
    for (const auto& s : summaries) {
        std::cout << "\n[sealed] sample_id=" << s.sample_id
                  << "\n  dir=" << s.sample_dir.string()
                  << "\n  resolution=" << s.width << "x" << s.height
                  << " frames=" << s.frame_count
                  << " unique_png=" << s.unique_png_count
                  << " dup=" << s.duplicate_count
                  << " actual_fps=" << s.actual_fps
                  << "\n  cap_p50=" << s.capture_p50_ms << "ms"
                  << " cap_p95=" << s.capture_p95_ms << "ms"
                  << " jit_p95=" << s.jitter_p95_ms << "ms"
                  << " drop_pace=" << s.pacing_dropped_slots
                  << " drop_wr=" << s.writer_dropped_count
                  << (s.resolution_changed ? " [RES_CHANGED]" : "")
                  << (s.recovered ? " [RECOVERED]" : "")
                  << "\n";
    }
}

} // namespace

int main(int argc, char** argv)
{
    try {
        CollectorCliOptions opts;
        if (!parse_args(argc, argv, opts)) {
            print_usage();
            return 2;
        }
        if (opts.show_help) {
            print_usage();
            return 0;
        }

        if (!opts.recover_sample_dir.empty()) {
            const std::filesystem::path dataset_root = opts.record_cfg.dataset_root.empty()
                    ? opts.recover_sample_dir.parent_path().parent_path()
                    : opts.record_cfg.dataset_root;
            const baas::FinalizedSampleSummary summary =
                    baas::BattleFrameRecorder::recover_sample(dataset_root, opts.recover_sample_dir);
            print_final_summaries({summary});
            return 0;
        }

        if (!opts.pack_png_sample_dir.empty()) {
#ifdef BAAS_ENABLE_MCAP_RECORDER
            const std::filesystem::path dataset_root = opts.record_cfg.dataset_root.empty()
                    ? opts.pack_png_sample_dir.parent_path().parent_path()
                    : opts.record_cfg.dataset_root;
            const baas::FinalizedSampleSummary summary =
                    baas::McapDatasetTools::pack_png_sample_to_mcap(
                            dataset_root,
                            opts.pack_png_sample_dir,
                            opts.pack_output_dir
                    );
            print_final_summaries({summary});
            return 0;
#else
            std::cerr << "Error: --pack-png-sample requires building with BUILD_BAAS_TOOLS=ON.\n";
            return 2;
#endif
        }

        if (opts.record_cfg.dataset_root.empty()) {
            std::cerr << "Error: --dataset-root is required.\n";
            print_usage();
            return 2;
        }

        if (opts.resource_root.empty()) {
            opts.resource_root = detect_resource_root(std::filesystem::path(argv[0]));
        }

#ifdef _WIN32
        SetConsoleCtrlHandler(console_ctrl_handler, TRUE);
#endif
        std::signal(SIGINT, posix_signal_handler);
        std::signal(SIGTERM, posix_signal_handler);

        baas::BAASLogConfig log_cfg;
        log_cfg.mode = baas::BAASLogMode::STDERR_ONLY;
        log_cfg.stderr_format = baas::BAASLogFormat::TEXT;
        log_cfg.role = "battle_collector";
        baas::BAASLogSystemGuard log_guard(log_cfg);

        baas::BAASSystemUtil::initWinsock();
        baas::init_path(opts.resource_root);
        baas::static_config = baas::BAASStaticConfig::getStaticConfig();
        baas::GameServer::init();

        baas::DeviceConnectConfig conn_cfg;
        conn_cfg.serial = opts.serial;
        conn_cfg.package_name = opts.package_name;
        conn_cfg.server = opts.record_cfg.server == "unknown" ? "auto" : opts.record_cfg.server;
        conn_cfg.language = opts.record_cfg.language == "unknown" ? "auto" : opts.record_cfg.language;
        conn_cfg.emulator_folder_path = opts.emulator_dir;

        baas::BAASConnection conn(conn_cfg);
        if (opts.record_cfg.server == "unknown" || opts.record_cfg.server == "auto") {
            opts.record_cfg.server = conn.get_server();
        }
        if (opts.record_cfg.language == "unknown" || opts.record_cfg.language == "auto") {
            opts.record_cfg.language = conn.get_language();
        }

        baas::BAASScreenshot screenshot(opts.record_cfg.screenshot_method, &conn, 0.0);
        screenshot.init();
        opts.record_cfg.is_lossy = screenshot.is_lossy();
        opts.record_cfg.enforce_720p = true;
        opts.record_cfg.collector_commit = GIT_HASH;

        baas::BattleFrameRecorder recorder(screenshot, opts.record_cfg);
        recorder.start();

        std::cout << "[collector] started mode="
                  << baas::BattleFrameRecorder::record_mode_to_string(opts.record_cfg.mode)
                  << " storage=" << baas::BattleFrameRecorder::storage_format_to_string(opts.record_cfg.storage_format)
                  << " fps=" << opts.record_cfg.target_fps
                  << " method=" << opts.record_cfg.screenshot_method
                  << " enforce_720p=true"
                  << " (keys: m=mark, c=clip, s=still, p=pause, i=status, q=quit)\n";

        auto last_ticker = std::chrono::steady_clock::now();
        bool paused_local = false;

        while (!g_stop_signal.load(std::memory_order_acquire) && recorder.is_running()) {
#ifdef _WIN32
            if (_kbhit()) {
                const int ch = _getch();
                if (ch == 'q' || ch == 'Q') {
                    g_stop_signal.store(true, std::memory_order_release);
                    break;
                }
                if (ch == 'm' || ch == 'M') {
                    recorder.mark_flag(1u);
                    std::cout << "[collector] marked current frame (MANUAL_MARKED).\n";
                } else if (ch == 'c' || ch == 'C') {
                    if (recorder.trigger_ring_clip()) {
                        std::cout << "[collector] ring_clip triggered (dumping pre + post window).\n";
                    } else {
                        std::cout << "[collector] ring_clip trigger ignored (wrong mode or clip active).\n";
                    }
                } else if (ch == 's' || ch == 'S') {
                    if (recorder.capture_still(0u, opts.still_burst)) {
                        std::cout << "[collector] captured still burst=" << opts.still_burst << ".\n";
                    } else {
                        std::cout << "[collector] still capture failed: " << recorder.status().last_error << "\n";
                    }
                } else if (ch == 'p' || ch == 'P') {
                    paused_local = !paused_local;
                    recorder.set_paused(paused_local);
                    std::cout << "[collector] " << (paused_local ? "paused" : "resumed") << ".\n";
                } else if (ch == 'i' || ch == 'I') {
                    print_live_status(recorder.status());
                }
            }
#endif
            const auto now = std::chrono::steady_clock::now();
            if (now - last_ticker >= std::chrono::seconds(1)) {
                print_live_status(recorder.status());
                last_ticker = now;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }

        recorder.stop();
        screenshot.exit();

        const baas::RecorderLiveStatus final_st = recorder.status();
        const std::vector<baas::FinalizedSampleSummary> summaries = recorder.finalized_samples();
        print_final_summaries(summaries);

        if (!final_st.last_error.empty()) {
            std::cerr << "[collector] note/error: " << final_st.last_error << "\n";
            if (summaries.empty()) {
                return 1;
            }
        }
        return 0;
    } catch (const std::exception& ex) {
        std::cerr << "baas_battle_collector error: " << ex.what() << "\n";
        return 1;
    }
}
