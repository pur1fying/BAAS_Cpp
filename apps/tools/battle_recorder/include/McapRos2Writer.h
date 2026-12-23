#ifndef BAAS_CPP_TOOLS_BATTLE_RECORDER_MCAPROS2WRITER_H_
#define BAAS_CPP_TOOLS_BATTLE_RECORDER_MCAPROS2WRITER_H_

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "ScreenshotFrame.h"
#include "baas_battle_recording.pb.h"
#include "core_defines.h"

BAAS_NAMESPACE_BEGIN

struct McapRos2WriterConfig {
    std::filesystem::path mcap_path;
    std::filesystem::path metadata_yaml_path;
    std::string frame_id = "baas_emulator";
    std::string image_topic = "/baas/frame/compressed";
    std::size_t worker_threads = 4;
    std::size_t max_buffer_bytes = 1024ULL * 1024ULL * 1024ULL;
    int png_compression = 1;
    std::uint64_t chunk_size_bytes = 8ULL * 1024ULL * 1024ULL;
};

struct McapRos2WriterStats {
    std::size_t queued_frames = 0;
    std::size_t in_flight_bytes = 0;
    std::uint64_t written_frames = 0;
    std::uint64_t dropped_frames = 0;
    std::uint64_t write_errors = 0;
    std::uint64_t bytes_written = 0;
    std::string last_error;
};

struct EntityMcapLocation {
    std::int32_t entity_id = -1;
    std::uint64_t png_offset = 0;
    std::uint32_t png_length = 0;
    std::uint64_t log_time_ns = 0;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    bool ok = false;
};

class McapRos2Writer {
public:
    explicit McapRos2Writer(McapRos2WriterConfig config);

    ~McapRos2Writer();

    McapRos2Writer(const McapRos2Writer&) = delete;
    McapRos2Writer& operator=(const McapRos2Writer&) = delete;

    void start();

    // Opens the MCAP sink without spawning PNG encoder worker threads (for offline pre-encoded PNG packing).
    void open_direct();

    [[nodiscard]] bool try_enqueue(
            std::int32_t entity_id,
            std::uint64_t log_time_ns,
            const ScreenshotFrame& frame
    );

    [[nodiscard]] bool write_preencoded_png(
            std::int32_t entity_id,
            std::uint64_t log_time_ns,
            std::uint32_t width,
            std::uint32_t height,
            const std::vector<std::uint8_t>& png_bytes
    );

    void drain();

    void seal(
            const baas::recording::v1::SampleMetadata& sample_meta,
            baas::recording::v1::TimelineIndex& timeline_index
    );

    void abort();

    [[nodiscard]] McapRos2WriterStats stats() const;

    [[nodiscard]] const std::vector<EntityMcapLocation>& entity_locations() const noexcept;

private:
    struct Impl;

    struct EncodeTask {
        std::int32_t entity_id = -1;
        std::uint64_t log_time_ns = 0;
        ScreenshotFrame frame;
        std::size_t byte_size = 0;
    };

    struct ReadyFrame {
        std::int32_t entity_id = -1;
        std::uint64_t log_time_ns = 0;
        std::uint32_t width = 0;
        std::uint32_t height = 0;
        std::vector<std::uint8_t> cdr_bytes;
        std::size_t png_offset_in_cdr = 0;
        std::uint32_t png_length = 0;
        bool failed = false;
        std::string error_message;
    };

    void worker_loop();

    void submit_ready_frame(ReadyFrame ready);

    void commit_ready_frame_locked(ReadyFrame& ready);

    void flush_last_chunk_locked();

    void resolve_flushed_chunk_locked();

    void record_error(const std::string& message);

    McapRos2WriterConfig config_;
    std::unique_ptr<Impl> impl_;
    std::vector<std::thread> workers_;

    mutable std::mutex queue_mutex_;
    std::condition_variable queue_cv_;
    std::condition_variable drain_cv_;
    std::deque<EncodeTask> queue_;
    std::size_t active_workers_ = 0;
    std::size_t in_flight_bytes_ = 0;
    bool workers_started_ = false;
    bool stopping_ = false;
    std::string last_error_;

    std::mutex mcap_mutex_;
    std::int32_t next_commit_entity_id_ = 0;
    std::map<std::int32_t, ReadyFrame> reorder_buffer_;
    std::vector<EntityMcapLocation> entity_locations_;
    bool opened_ = false;
    bool sealed_ = false;

    std::atomic<std::uint64_t> written_frames_{0};
    std::atomic<std::uint64_t> dropped_frames_{0};
    std::atomic<std::uint64_t> write_errors_{0};
    std::atomic<std::uint64_t> bytes_written_{0};
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_TOOLS_BATTLE_RECORDER_MCAPROS2WRITER_H_
