#ifndef BAAS_CPP_TOOLS_BATTLE_RECORDER_ASYNCPNGWRITER_H_
#define BAAS_CPP_TOOLS_BATTLE_RECORDER_ASYNCPNGWRITER_H_

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "ScreenshotFrame.h"
#include "core_defines.h"

BAAS_NAMESPACE_BEGIN

struct AsyncPngWriterConfig {
    std::size_t worker_threads = 4;
    std::size_t max_buffer_bytes = 1024ULL * 1024ULL * 1024ULL;
    int png_compression = 1;
};

struct AsyncPngWriterStats {
    std::size_t queued_frames = 0;
    std::size_t in_flight_bytes = 0;
    std::uint64_t written_frames = 0;
    std::uint64_t dropped_frames = 0;
    std::uint64_t write_errors = 0;
    std::uint64_t bytes_written = 0;
    std::string last_error;
};

class AsyncPngWriter {
public:
    explicit AsyncPngWriter(AsyncPngWriterConfig config = {});

    ~AsyncPngWriter();

    AsyncPngWriter(const AsyncPngWriter&) = delete;
    AsyncPngWriter& operator=(const AsyncPngWriter&) = delete;

    void start();

    [[nodiscard]] bool try_enqueue(
            const std::filesystem::path& output_path,
            const ScreenshotFrame& frame
    );

    void drain();

    [[nodiscard]] AsyncPngWriterStats stats() const;

private:
    struct WriteTask {
        std::filesystem::path output_path;
        ScreenshotFrame frame;
        std::size_t byte_size = 0;
    };

    void worker_loop();

    AsyncPngWriterConfig config_;
    std::vector<std::thread> workers_;

    mutable std::mutex mutex_;
    std::condition_variable cv_;
    std::condition_variable drain_cv_;
    std::deque<WriteTask> queue_;
    std::size_t active_workers_ = 0;
    std::size_t in_flight_bytes_ = 0;
    bool started_ = false;
    bool stopping_ = false;
    std::string last_error_;

    std::atomic<std::uint64_t> written_frames_{0};
    std::atomic<std::uint64_t> dropped_frames_{0};
    std::atomic<std::uint64_t> write_errors_{0};
    std::atomic<std::uint64_t> bytes_written_{0};
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_TOOLS_BATTLE_RECORDER_ASYNCPNGWRITER_H_
