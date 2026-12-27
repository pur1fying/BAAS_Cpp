#ifndef BAAS_CPP_LOG_BAASLOGINTERNAL_H_
#define BAAS_CPP_LOG_BAASLOGINTERNAL_H_

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include <spdlog/details/circular_q.h>
#include <spdlog/formatter.h>
#include <spdlog/sinks/base_sink.h>
#include <spdlog/sinks/sink.h>
#include <spdlog/spdlog.h>

#include "core_defines.h"
#include "log/BAASLogTypes.h"

BAAS_NAMESPACE_BEGIN

inline constexpr std::string_view kBAASLogBinaryMagic = "\x01\xBA\xA5\x01";

struct BAASLogFormatContext {
    std::int64_t pid = 0;
    std::string role;
    std::string config_id;
    std::string run_id;
    std::vector<std::string> redact_secrets;
};

spdlog::level::level_enum baas_to_spdlog_level(BAASLogLevel level) noexcept;
BAASLogLevel baas_from_spdlog_level(spdlog::level::level_enum level) noexcept;

void baas_format_log_record(
        const spdlog::details::log_msg& msg,
        const BAASLogFormatContext& ctx,
        BAASLogFormat format,
        spdlog::memory_buf_t& dest
);

std::string baas_format_drop_warning_line(
        std::chrono::system_clock::time_point now,
        const BAASLogFormatContext& ctx,
        BAASLogFormat format,
        std::uint64_t dropped
);

class BAASLogFormatter final : public spdlog::formatter {
public:
    BAASLogFormatter(
            std::shared_ptr<const BAASLogFormatContext> ctx,
            BAASLogFormat format
    );

    void format(
            const spdlog::details::log_msg& msg,
            spdlog::memory_buf_t& dest
    ) override;

    [[nodiscard]] std::unique_ptr<spdlog::formatter> clone() const override;

private:
    std::shared_ptr<const BAASLogFormatContext> ctx_;
    BAASLogFormat format_ = BAASLogFormat::JSONL;
};

class BAASDailyRotatingFileSink final : public spdlog::sinks::base_sink<std::mutex> {
public:
    BAASDailyRotatingFileSink(
            std::filesystem::path log_dir,
            std::string role,
            std::string config_id,
            std::int64_t pid,
            BAASLogFormat file_format,
            std::size_t max_file_size_bytes,
            std::size_t max_rotated_files,
            BAASLogClockFn clock_fn
    );

    ~BAASDailyRotatingFileSink() noexcept override;

    [[nodiscard]] std::filesystem::path current_file_path() const;

protected:
    void sink_it_(const spdlog::details::log_msg& msg) override;
    void flush_() override;

private:
    void open_for_time_locked(std::chrono::system_clock::time_point tp);
    void rotate_size_locked();
    void close_file_locked() noexcept;

    std::filesystem::path log_dir_;
    std::string safe_role_;
    std::string safe_config_id_;
    std::int64_t pid_ = 0;
    std::string ext_;
    std::size_t max_file_size_bytes_ = 10U * 1024U * 1024U;
    std::size_t max_rotated_files_ = 4;
    BAASLogClockFn clock_fn_;

    int active_year_ = -1;
    int active_month_ = -1;
    int active_day_ = -1;
    std::filesystem::path active_base_path_;
    std::FILE* file_ = nullptr;
    std::size_t current_size_ = 0;
    std::vector<char> io_buffer_;
    mutable std::mutex path_mutex_;
    std::filesystem::path current_path_;
};

class BAASNonBlockingStderrSink final : public spdlog::sinks::base_sink<std::mutex> {
public:
    BAASNonBlockingStderrSink(
            std::shared_ptr<const BAASLogFormatContext> ctx,
            BAASLogFormat format,
            BAASLogClockFn clock_fn
    );

    [[nodiscard]] std::uint64_t dropped_count() const noexcept
    {
        return dropped_total_.load(std::memory_order_relaxed);
    }

protected:
    void sink_it_(const spdlog::details::log_msg& msg) override;
    void flush_() override;

private:
    bool try_drain_pending_locked() noexcept;
    bool try_write_line_locked(std::string_view line) noexcept;
    void maybe_emit_drop_warning_locked(bool force_now) noexcept;
    std::size_t write_nonblocking_chunk_locked(
            const char* data,
            std::size_t len,
            bool& would_block
    ) noexcept;

    std::shared_ptr<const BAASLogFormatContext> ctx_;
    BAASLogFormat format_ = BAASLogFormat::JSONL;
    BAASLogClockFn clock_fn_;
    std::size_t chunk_limit_ = 4096;
    bool is_pipe_ = false;
#ifdef _WIN32
    void* stderr_handle_ = nullptr;
#else
    int stderr_fd_ = 2;
#endif
    std::string pending_line_;
    std::size_t pending_offset_ = 0;
    std::atomic<std::uint64_t> dropped_total_{0};
    std::uint64_t unreported_drops_ = 0;
    std::chrono::steady_clock::time_point last_warn_time_{};
    bool has_warned_ = false;
};

class BAASRingBufferSink final : public spdlog::sinks::sink {
public:
    explicit BAASRingBufferSink(std::size_t capacity);

    void log(const spdlog::details::log_msg& msg) override;
    void flush() override;
    void set_pattern(const std::string& pattern) override;
    void set_formatter(std::unique_ptr<spdlog::formatter> sink_formatter) override;

    [[nodiscard]] bool try_emergency_flush_to(const std::filesystem::path& output_path) noexcept;

private:
    std::mutex mutex_;
    std::unique_ptr<spdlog::formatter> formatter_;
    spdlog::details::circular_q<std::string> ring_;
};

class BAASFlushFenceSink final : public spdlog::sinks::sink {
public:
    explicit BAASFlushFenceSink(std::function<void()> flush_peers = {});

    void log(const spdlog::details::log_msg& msg) override;
    void flush() override;
    void set_pattern(const std::string& pattern) override;
    void set_formatter(std::unique_ptr<spdlog::formatter> sink_formatter) override;

    [[nodiscard]] std::mutex& post_mutex() noexcept
    {
        return post_mutex_;
    }

    [[nodiscard]] std::uint64_t allocate_epoch() noexcept;
    void request_inline_flush(std::uint64_t target_epoch) noexcept;
    void mark_shutdown() noexcept;
    [[nodiscard]] bool is_shutdown() const noexcept;
    bool wait_for_epoch(
            std::uint64_t target_epoch,
            std::chrono::milliseconds timeout
    ) noexcept;

private:
    std::function<void()> flush_peers_;
    std::mutex post_mutex_;
    mutable std::mutex mutex_;
    std::condition_variable cv_;
    std::uint64_t requested_epoch_ = 0;
    std::uint64_t completed_epoch_ = 0;
    std::atomic<std::uint64_t> inline_flush_target_{0};
    bool shutdown_ = false;
};

std::size_t baas_sweep_log_retention(
        const std::filesystem::path& log_dir,
        const BAASLogRetentionConfig& retention,
        const BAASLogClockFn& clock_fn,
        const std::filesystem::path& active_file
) noexcept;

BAAS_NAMESPACE_END

#endif // BAAS_CPP_LOG_BAASLOGINTERNAL_H_
