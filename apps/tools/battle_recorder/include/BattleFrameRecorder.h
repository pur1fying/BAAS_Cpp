#ifndef BAAS_CPP_TOOLS_BATTLE_RECORDER_BATTLEFRAMERECORDER_H_
#define BAAS_CPP_TOOLS_BATTLE_RECORDER_BATTLEFRAMERECORDER_H_

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "AsyncPngWriter.h"
#include "TimelineJournal.h"
#include "core_defines.h"
#include "device/screenshot/BAASPacedFrameStream.h"
#include "device/screenshot/BAASScreenshot.h"

BAAS_NAMESPACE_BEGIN

enum class RecordMode : std::uint8_t {
    SESSION,
    RING_CLIP,
    STILL
};

enum class StorageFormat : std::uint8_t {
    PNG,
    MCAP
};

#ifdef BAAS_ENABLE_MCAP_RECORDER
class McapRos2Writer;
#endif

struct BattleRecordConfig {
    std::filesystem::path dataset_root;
    std::string sample_id;
    RecordMode mode = RecordMode::SESSION;
    StorageFormat storage_format = StorageFormat::PNG;

    double target_fps = 30.0;
    double duration_sec = 0.0;
    double ring_pre_sec = 5.0;
    double ring_post_sec = 3.0;

    bool dedup_exact = true;
    bool enforce_720p = true;
    int png_compression = 1;
    std::size_t writer_threads = 4;
    std::size_t max_buffer_mb = 1024;
    std::int32_t spin_tail_us = 1500;

    // Sample metadata written to sample_meta.json
    std::string server = "unknown";
    std::string language = "unknown";
    std::string emulator = "mumu";
    std::string screenshot_method = "nemu";
    bool is_lossy = false;
    std::string battle_type = "normal";
    int slot_count = 3;
    double max_cost = 10.0;
    std::string boss;
    std::string graphics_quality = "unknown";
    bool graphics_bloom = false;
    int game_fps = 60;
    std::vector<std::string> formation;
    std::vector<std::string> scene_tags;
    std::string collector_commit;
};

struct RecorderLiveStatus {
    bool running = false;
    bool paused = false;
    bool resolution_changed = false;
    std::uint64_t total_ticks = 0;
    std::uint64_t unique_png_enqueued = 0;
    std::uint64_t unique_png_written = 0;
    std::uint64_t duplicate_ticks = 0;
    std::uint64_t pacing_dropped_slots = 0;
    std::uint64_t writer_dropped_frames = 0;
    std::uint64_t write_errors = 0;
    std::size_t queued_png_frames = 0;
    std::size_t in_flight_bytes = 0;
    std::size_t ring_buffered_frames = 0;
    std::uint32_t clips_saved = 0;
    double last_capture_ms = 0.0;
    double last_jitter_ms = 0.0;
    std::string last_error;
};

struct FinalizedSampleSummary {
    std::string sample_id;
    std::filesystem::path sample_dir;
    std::uint64_t frame_count = 0;
    std::uint64_t unique_png_count = 0;
    std::uint64_t duplicate_count = 0;
    std::uint64_t pacing_dropped_slots = 0;
    std::uint64_t writer_dropped_count = 0;
    int width = 0;
    int height = 0;
    double actual_fps = 0.0;
    double capture_p50_ms = 0.0;
    double capture_p95_ms = 0.0;
    double jitter_p95_ms = 0.0;
    bool resolution_changed = false;
    bool recovered = false;
};

class BattleFrameRecorder {
public:
    BattleFrameRecorder(
            BAASScreenshot& screenshot,
            BattleRecordConfig config
    );

    ~BattleFrameRecorder();

    BattleFrameRecorder(const BattleFrameRecorder&) = delete;
    BattleFrameRecorder& operator=(const BattleFrameRecorder&) = delete;

    void start();

    void stop();

    void set_paused(bool paused) noexcept;

    void mark_flag(std::uint32_t flag_bits) noexcept;

    [[nodiscard]] bool trigger_ring_clip(const std::string& extra_tag = "");

    [[nodiscard]] bool capture_still(
            std::uint32_t manual_flags = 0,
            int burst_count = 1
    );

    [[nodiscard]] bool is_running() const noexcept;

    [[nodiscard]] RecorderLiveStatus status() const;

    [[nodiscard]] std::vector<FinalizedSampleSummary> finalized_samples() const;

    [[nodiscard]] static FinalizedSampleSummary recover_sample(
            const std::filesystem::path& dataset_root,
            const std::filesystem::path& sample_dir
    );

    [[nodiscard]] static std::string format_frame_filename(std::int32_t frame_idx);

    [[nodiscard]] static std::string record_mode_to_string(RecordMode mode);

    [[nodiscard]] static std::string storage_format_to_string(StorageFormat format);

private:
    struct RingEntry {
        PacedFrame paced;
        std::uint32_t manual_flags = 0;
    };

    struct ActiveSample {
        std::string sample_id;
        std::filesystem::path sample_dir;
        std::filesystem::path frames_dir;
        std::string extra_tag;
        int width = 0;
        int height = 0;
        std::int32_t next_entity_frame_id = 0;
        std::int32_t last_written_frame_id = -1;
        std::uint64_t unique_enqueued = 0;
        std::uint64_t duplicate_count = 0;
        std::uint64_t writer_dropped = 0;
        bool resolution_changed = false;
        std::int64_t start_epoch_ns = 0;
        bool has_first_capture_us = false;
        std::int64_t first_capture_start_us = 0;
        std::vector<TimelineJournalRecord> records;
        TimelineJournal journal;
        std::unique_ptr<AsyncPngWriter> writer;
#ifdef BAAS_ENABLE_MCAP_RECORDER
        std::unique_ptr<McapRos2Writer> mcap_writer;
#endif
    };

    void run_session_loop();

    void run_ring_clip_loop();

    [[nodiscard]] std::unique_ptr<ActiveSample> open_sample(
            const std::string& sample_id,
            const std::string& extra_tag
    );

    [[nodiscard]] bool append_frame_to_sample(
            ActiveSample& sample,
            const PacedFrame& paced,
            std::uint32_t manual_flags,
            bool allow_dedup
    );

    [[nodiscard]] FinalizedSampleSummary finalize_sample(std::unique_ptr<ActiveSample> sample);

    [[nodiscard]] bool validate_resolution(
            const ScreenshotFrame& frame,
            int& expected_w,
            int& expected_h,
            bool& out_res_changed
    );

    [[nodiscard]] std::string make_default_sample_id() const;

    void set_error(const std::string& message);

    BAASScreenshot& screenshot_;
    BattleRecordConfig config_;

    std::unique_ptr<BAASPacedFrameStream> stream_;
    std::unique_ptr<ActiveSample> still_sample_;
    std::thread dispatch_thread_;

    std::atomic<bool> stop_requested_{false};
    std::atomic<bool> running_{false};
    std::atomic<bool> paused_{false};
    std::atomic<bool> resolution_changed_{false};
    std::atomic<std::uint32_t> pending_manual_flags_{0};

    std::atomic<std::uint64_t> total_ticks_{0};
    std::atomic<std::uint64_t> unique_enqueued_{0};
    std::atomic<std::uint64_t> duplicate_ticks_{0};
    std::atomic<std::uint64_t> writer_dropped_{0};
    std::atomic<std::uint32_t> clips_saved_{0};
    std::atomic<double> last_capture_ms_{0.0};
    std::atomic<double> last_jitter_ms_{0.0};

    mutable std::mutex mutex_;
    std::string last_error_;
    std::vector<FinalizedSampleSummary> finalized_;

    // Ring-clip trigger handoff
    bool ring_trigger_pending_ = false;
    std::string ring_trigger_tag_;
    std::size_t ring_buffered_count_ = 0;

    // Live writer stats snapshot updated by dispatch thread
    AsyncPngWriterStats cached_writer_stats_;
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_TOOLS_BATTLE_RECORDER_BATTLEFRAMERECORDER_H_
