#ifndef BAAS_CPP_LOG_BAASLOGINTERNAL_H_
#define BAAS_CPP_LOG_BAASLOGINTERNAL_H_

#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <filesystem>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include "core_defines.h"
#include "log/BAASLogTypes.h"

BAAS_NAMESPACE_BEGIN

struct BAASLogStrSpan {
    std::size_t offset = 0;
    std::size_t len = 0;
};

struct BAASLogRecordField {
    std::size_t key_offset = 0;
    std::size_t key_len = 0;
    union {
        BAASLogStrSpan str_ref;
        std::int64_t i64_val = 0;
        std::uint64_t u64_val;
        double dbl_val;
        bool bool_val;
    };
    BAASLogFieldKind kind = BAASLogFieldKind::STRING;
};

struct BAASLogRecord {
    std::uint64_t seq = 0;
    std::chrono::system_clock::time_point timestamp{};
    BAASLogLevel level = BAASLogLevel::INFO;
    std::size_t target_len = 0;
    std::size_t event_len = 0;
    std::string text_blob;
    std::vector<BAASLogRecordField> fields;

    [[nodiscard]] std::string_view target_view() const noexcept { return {text_blob.data(), target_len}; }
    [[nodiscard]] std::string_view event_view() const noexcept { return {text_blob.data() + target_len, event_len}; }
    [[nodiscard]] std::string_view field_key(const BAASLogRecordField& f) const noexcept { return {text_blob.data() + f.key_offset, f.key_len}; }
    [[nodiscard]] std::string_view field_str(const BAASLogRecordField& f) const noexcept { return {text_blob.data() + f.str_ref.offset, f.str_ref.len}; }

    void clamp_buffers() noexcept
    {
        if (text_blob.capacity() > 16384U) {
            std::string().swap(text_blob);
        }
        if (fields.capacity() > 64U) {
            std::vector<BAASLogRecordField>().swap(fields);
        }
    }
};

struct BAASLogFormatContext {
    std::int64_t pid = 0;
    std::string role;
    std::string config_id;
    std::string run_id;
    std::vector<std::string> redact_secrets;
    std::string jsonl_meta_suffix;
};

struct BAASUtcTimestampCache {
    std::int64_t cached_sec = (std::numeric_limits<std::int64_t>::min)();
    std::array<char, 19> ymdhms{};
};

struct BAASFileCloser {
    void operator()(std::FILE* fp) const noexcept;
};

using BAASUniqueFile = std::unique_ptr<std::FILE, BAASFileCloser>;

[[nodiscard]] std::int64_t baas_current_pid() noexcept;
void baas_prepare_format_context(BAASLogFormatContext& ctx);

void baas_format_log_record(
        const BAASLogRecord& record,
        const BAASLogFormatContext& ctx,
        BAASLogFormat format,
        BAASUtcTimestampCache& ts_cache,
        std::string& scratch,
        std::string& dest
);

std::string baas_format_drop_warning_line(
        std::chrono::system_clock::time_point now,
        const BAASLogFormatContext& ctx,
        BAASLogFormat format,
        std::uint64_t dropped
);

#ifdef __ANDROID__
void baas_write_android_logcat(BAASLogLevel level, std::string_view formatted_line) noexcept;
#endif

[[nodiscard]] bool baas_write_emergency_file(
        const std::filesystem::path& output_path,
        std::string_view content
) noexcept;

class BAASDailyRotatingFileSink final {
public:
    BAASDailyRotatingFileSink(
            std::filesystem::path log_dir,
            std::string role,
            std::string config_id,
            std::int64_t pid,
            BAASLogFormat file_format,
            std::size_t max_file_size_bytes,
            std::size_t max_rotated_files,
            BAASLogRetentionConfig retention,
            bool sweep_on_rollover,
            BAASLogClockFn clock_fn
    );
    ~BAASDailyRotatingFileSink() noexcept;
    BAASDailyRotatingFileSink(const BAASDailyRotatingFileSink&) = delete;
    BAASDailyRotatingFileSink& operator=(const BAASDailyRotatingFileSink&) = delete;

    void write_line(std::chrono::system_clock::time_point tp, std::string_view formatted);
    void flush() noexcept;
    [[nodiscard]] std::filesystem::path current_file_path() const;

private:
    std::string build_stem(const std::tm& local_tm, std::uint64_t roll_seq) const;
    void configure_open_file() noexcept;
    void open_for_time(std::chrono::system_clock::time_point tp);
    void rotate_size(std::chrono::system_clock::time_point tp);
    void set_current_path(const std::filesystem::path& path);
    void schedule_open_retry() noexcept;

    std::filesystem::path log_dir_;
    std::string safe_role_;
    std::string safe_config_id_;
    std::int64_t pid_ = 0;
    std::string ext_;
    std::size_t max_file_size_bytes_ = 10U * 1024U * 1024U;
    std::size_t max_rotated_files_ = 4;
    BAASLogRetentionConfig retention_;
    bool sweep_on_rollover_ = false;
    BAASLogClockFn clock_fn_;

    int active_year_ = -1;
    int active_month_ = -1;
    int active_day_ = -1;
    std::time_t next_day_epoch_sec_ = 0;
    std::uint64_t roll_seq_ = 0;
    std::filesystem::path active_base_path_;
    BAASUniqueFile file_;
    std::size_t current_size_ = 0;
    std::vector<char> io_buffer_;
    std::chrono::steady_clock::time_point next_open_retry_{};
    std::chrono::milliseconds open_retry_backoff_{250};
    mutable std::mutex path_mutex_;
    std::filesystem::path current_path_;
};

class BAASNonBlockingStderrSink final {
public:
    BAASNonBlockingStderrSink(
            std::shared_ptr<const BAASLogFormatContext> ctx,
            BAASLogFormat format,
            BAASLogClockFn clock_fn
    );
    ~BAASNonBlockingStderrSink() noexcept;
    BAASNonBlockingStderrSink(const BAASNonBlockingStderrSink&) = delete;
    BAASNonBlockingStderrSink& operator=(const BAASNonBlockingStderrSink&) = delete;

    void write_line(std::string_view line) noexcept;
    void flush() noexcept;
    [[nodiscard]] std::uint64_t dropped_count() const noexcept { return dropped_total_.load(std::memory_order_relaxed); }

private:
    bool try_drain_pending() noexcept;
    bool try_write_line(std::string_view line) noexcept;
    void maybe_emit_drop_warning(bool force_now) noexcept;
    std::size_t write_nonblocking_chunk(const char* data, std::size_t len, bool& would_block) noexcept;

    std::shared_ptr<const BAASLogFormatContext> ctx_;
    BAASLogFormat format_ = BAASLogFormat::JSONL;
    BAASLogClockFn clock_fn_;
    std::size_t chunk_limit_ = 4096;
    bool is_pipe_ = false;
    bool pipe_write_disabled_ = false;
#ifdef _WIN32
    std::intptr_t stderr_handle_ = -1;
    std::uint32_t saved_pipe_mode_ = 0;
    bool restore_pipe_mode_ = false;
#else
    int stderr_fd_ = 2;
    int saved_fd_flags_ = -1;
    bool restore_fd_flags_ = false;
#endif
    std::string pending_line_;
    std::size_t pending_offset_ = 0;
    std::atomic<std::uint64_t> dropped_total_{0};
    std::uint64_t unreported_drops_ = 0;
    std::chrono::steady_clock::time_point last_warn_time_{};
    bool has_warned_ = false;
};

class BAASRingBufferSink final {
public:
    explicit BAASRingBufferSink(std::size_t capacity);
    void push(const BAASLogRecord& record);
    [[nodiscard]] bool try_snapshot(std::vector<BAASLogRecord>& out_records, std::uint64_t& last_seq_out) noexcept;
    [[nodiscard]] std::size_t capacity() const noexcept { return capacity_; }

private:
    std::mutex mutex_;
    std::vector<BAASLogRecord> ring_;
    std::size_t capacity_ = 1;
    std::size_t head_ = 0;
    std::size_t count_ = 0;
    std::uint64_t last_seq_ = 0;
};

std::size_t baas_sweep_log_retention(
        const std::filesystem::path& log_dir,
        const BAASLogRetentionConfig& retention,
        const BAASLogClockFn& clock_fn,
        const std::filesystem::path& active_file
) noexcept;

BAAS_NAMESPACE_END

#endif // BAAS_CPP_LOG_BAASLOGINTERNAL_H_
