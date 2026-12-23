#include "BattleFrameRecorder.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <ctime>
#include <exception>
#include <fstream>
#include <iomanip>
#include <sstream>
#include <unordered_set>
#include <utility>

#include <nlohmann/json.hpp>

#include "BAASExceptions.h"
#ifdef BAAS_ENABLE_MCAP_RECORDER
#include "McapDatasetTools.h"
#include "McapRos2Writer.h"
#endif

BAAS_NAMESPACE_BEGIN

namespace {

constexpr int kRequiredWidth = 1280;
constexpr int kRequiredHeight = 720;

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

[[nodiscard]] std::string current_iso8601_local()
{
    const auto now = std::chrono::system_clock::now();
    const std::time_t tt = std::chrono::system_clock::to_time_t(now);
    std::tm tm_local{};
#ifdef _WIN32
    localtime_s(&tm_local, &tt);
#else
    localtime_r(&tt, &tm_local);
#endif
    std::ostringstream oss;
    oss << std::put_time(&tm_local, "%Y-%m-%dT%H:%M:%S");
    return oss.str();
}

[[nodiscard]] std::string current_compact_timestamp()
{
    const auto now = std::chrono::system_clock::now();
    const std::time_t tt = std::chrono::system_clock::to_time_t(now);
    std::tm tm_local{};
#ifdef _WIN32
    localtime_s(&tm_local, &tt);
#else
    localtime_r(&tt, &tm_local);
#endif
    std::ostringstream oss;
    oss << std::put_time(&tm_local, "%Y%m%d_%H%M%S");
    return oss.str();
}

[[nodiscard]] std::string sanitize_id_token(const std::string& raw)
{
    std::string out;
    out.reserve(raw.size());
    for (const char ch : raw) {
        if ((ch >= 'a' && ch <= 'z') ||
            (ch >= 'A' && ch <= 'Z') ||
            (ch >= '0' && ch <= '9') ||
            ch == '_' ||
            ch == '-') {
            out.push_back(ch);
        } else if (ch == ' ' || ch == '/' || ch == '\\') {
            out.push_back('_');
        }
    }
    return out;
}

[[nodiscard]] FinalizedSampleSummary compute_summary_from_records(
        const std::string& sample_id,
        const std::filesystem::path& sample_dir,
        const std::vector<TimelineJournalRecord>& records,
        int width,
        int height,
        bool resolution_changed,
        bool recovered
)
{
    FinalizedSampleSummary summary;
    summary.sample_id = sample_id;
    summary.sample_dir = sample_dir;
    summary.frame_count = records.size();
    summary.width = width;
    summary.height = height;
    summary.resolution_changed = resolution_changed;
    summary.recovered = recovered;

    std::vector<double> capture_ms;
    std::vector<double> abs_jitter_ms;
    capture_ms.reserve(records.size());
    abs_jitter_ms.reserve(records.size());

    std::int32_t max_entity_id = -1;
    for (const auto& r : records) {
        if ((r.record_flags & kRecordFlagExactDup) != 0) {
            ++summary.duplicate_count;
        }
        if ((r.record_flags & kRecordFlagWriterDropped) != 0 || r.ref_frame < 0) {
            ++summary.writer_dropped_count;
        } else if (r.ref_frame > max_entity_id) {
            max_entity_id = r.ref_frame;
        }
        summary.pacing_dropped_slots += r.dropped_before;
        if (r.capture_done_us >= r.capture_start_us) {
            capture_ms.push_back(static_cast<double>(r.capture_done_us - r.capture_start_us) / 1000.0);
        }
        abs_jitter_ms.push_back(std::abs(static_cast<double>(r.jitter_us)) / 1000.0);
    }

    if (max_entity_id >= 0) {
        // Count unique written PNGs accurately from distinct non-negative ref_frame values.
        std::vector<std::uint8_t> seen(static_cast<std::size_t>(max_entity_id) + 1u, 0u);
        std::uint64_t unique_cnt = 0;
        for (const auto& r : records) {
            if (r.ref_frame >= 0 && seen[static_cast<std::size_t>(r.ref_frame)] == 0u) {
                seen[static_cast<std::size_t>(r.ref_frame)] = 1u;
                ++unique_cnt;
            }
        }
        summary.unique_png_count = unique_cnt;
    }

    if (records.size() >= 2) {
        const std::int64_t span_us = records.back().capture_start_us - records.front().capture_start_us;
        if (span_us > 0) {
            summary.actual_fps = static_cast<double>(records.size() - 1) * 1e6 / static_cast<double>(span_us);
        }
    }

    summary.capture_p50_ms = compute_percentile(capture_ms, 0.50);
    summary.capture_p95_ms = compute_percentile(capture_ms, 0.95);
    summary.jitter_p95_ms = compute_percentile(abs_jitter_ms, 0.95);
    return summary;
}

} // namespace

BattleFrameRecorder::BattleFrameRecorder(
        BAASScreenshot& screenshot,
        BattleRecordConfig config
)
    : screenshot_(screenshot),
      config_(std::move(config))
{
    if (config_.dataset_root.empty()) {
        throw ValueError("BattleFrameRecorder: dataset_root must not be empty.");
    }
#ifndef BAAS_ENABLE_MCAP_RECORDER
    if (config_.storage_format == StorageFormat::MCAP) {
        throw ValueError("BattleFrameRecorder: StorageFormat::MCAP requires building with BUILD_BAAS_TOOLS=ON.");
    }
#endif
    if (config_.sample_id.empty()) {
        config_.sample_id = make_default_sample_id();
    }
}

BattleFrameRecorder::~BattleFrameRecorder()
{
    stop();
}

std::string BattleFrameRecorder::format_frame_filename(std::int32_t frame_idx)
{
    std::ostringstream oss;
    oss << std::setw(6) << std::setfill('0') << frame_idx << ".png";
    return oss.str();
}

std::string BattleFrameRecorder::record_mode_to_string(RecordMode mode)
{
    switch (mode) {
        case RecordMode::SESSION:
            return "session";
        case RecordMode::RING_CLIP:
            return "ring_clip";
        case RecordMode::STILL:
            return "still";
    }
    return "session";
}

std::string BattleFrameRecorder::storage_format_to_string(StorageFormat format)
{
    switch (format) {
        case StorageFormat::MCAP:
            return "mcap";
        case StorageFormat::PNG:
            return "png";
    }
    return "png";
}

std::string BattleFrameRecorder::make_default_sample_id() const
{
    std::ostringstream oss;
    oss << current_compact_timestamp();
    const std::string srv = sanitize_id_token(config_.server);
    const std::string method = sanitize_id_token(config_.screenshot_method);
    const std::string boss = sanitize_id_token(config_.boss);
    if (!srv.empty()) {
        oss << "_" << srv;
    }
    if (!method.empty()) {
        oss << "_" << method;
    }
    if (!boss.empty()) {
        oss << "_" << boss;
    }
    oss << "_" << record_mode_to_string(config_.mode);
    if (config_.mode != RecordMode::STILL && config_.target_fps > 0.0) {
        oss << "_" << static_cast<int>(std::llround(config_.target_fps)) << "fps";
    }
    return oss.str();
}

void BattleFrameRecorder::start()
{
    if (running_.load(std::memory_order_acquire)) {
        return;
    }
    if (dispatch_thread_.joinable()) {
        dispatch_thread_.join();
    }

    std::filesystem::create_directories(config_.dataset_root / "samples");

    stop_requested_.store(false, std::memory_order_release);
    paused_.store(false, std::memory_order_release);
    resolution_changed_.store(false, std::memory_order_release);
    pending_manual_flags_.store(0, std::memory_order_release);
    total_ticks_.store(0, std::memory_order_relaxed);
    unique_enqueued_.store(0, std::memory_order_relaxed);
    duplicate_ticks_.store(0, std::memory_order_relaxed);
    writer_dropped_.store(0, std::memory_order_relaxed);
    clips_saved_.store(0, std::memory_order_relaxed);
    last_capture_ms_.store(0.0, std::memory_order_relaxed);
    last_jitter_ms_.store(0.0, std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        last_error_.clear();
        ring_trigger_pending_ = false;
        ring_trigger_tag_.clear();
        ring_buffered_count_ = 0;
        cached_writer_stats_ = AsyncPngWriterStats{};
    }

    if (config_.mode == RecordMode::STILL) {
        still_sample_ = open_sample(config_.sample_id, "");
        running_.store(true, std::memory_order_release);
        return;
    }

    PacedFrameStreamConfig stream_cfg;
    stream_cfg.target_fps = config_.target_fps;
    stream_cfg.spin_tail_us = config_.spin_tail_us;
    stream_cfg.detect_exact_duplicate = config_.dedup_exact;
    stream_cfg.latest_only = false;

    if (config_.mode == RecordMode::RING_CLIP) {
        const std::size_t pre_slots = static_cast<std::size_t>(
                std::ceil((std::max)(1.0, config_.target_fps) * (std::max)(0.5, config_.ring_pre_sec))
        );
        const std::size_t post_slots = static_cast<std::size_t>(
                std::ceil((std::max)(1.0, config_.target_fps) * (std::max)(0.5, config_.ring_post_sec))
        );
        stream_cfg.queue_capacity = 64;
        stream_cfg.native_pool_capacity = pre_slots + post_slots + 32;
    } else {
        stream_cfg.queue_capacity = 64;
        stream_cfg.native_pool_capacity = config_.writer_threads * 6u + 32u;
    }

    stream_ = std::make_unique<BAASPacedFrameStream>(screenshot_, stream_cfg);
    running_.store(true, std::memory_order_release);
    stream_->start();

    if (config_.mode == RecordMode::SESSION) {
        dispatch_thread_ = std::thread(&BattleFrameRecorder::run_session_loop, this);
    } else {
        dispatch_thread_ = std::thread(&BattleFrameRecorder::run_ring_clip_loop, this);
    }
}

void BattleFrameRecorder::stop()
{
    stop_requested_.store(true, std::memory_order_release);

    if (stream_) {
        stream_->stop();
    }
    if (dispatch_thread_.joinable()) {
        dispatch_thread_.join();
    }
    stream_.reset();

    if (still_sample_) {
        auto sample = std::move(still_sample_);
        if (!sample->records.empty()) {
            const FinalizedSampleSummary summary = finalize_sample(std::move(sample));
            std::lock_guard<std::mutex> lock(mutex_);
            finalized_.push_back(summary);
        } else {
            sample->journal.close();
            if (sample->writer) {
                sample->writer->drain();
            }
#ifdef BAAS_ENABLE_MCAP_RECORDER
            if (sample->mcap_writer) {
                sample->mcap_writer->abort();
            }
#endif
            std::error_code ec;
            std::filesystem::remove_all(sample->sample_dir, ec);
        }
    }

    running_.store(false, std::memory_order_release);
}

void BattleFrameRecorder::set_paused(bool paused) noexcept
{
    paused_.store(paused, std::memory_order_release);
}

void BattleFrameRecorder::mark_flag(std::uint32_t flag_bits) noexcept
{
    pending_manual_flags_.fetch_or(flag_bits, std::memory_order_acq_rel);
}

bool BattleFrameRecorder::trigger_ring_clip(const std::string& extra_tag)
{
    if (config_.mode != RecordMode::RING_CLIP || !running_.load(std::memory_order_acquire)) {
        return false;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (ring_trigger_pending_) {
        return false;
    }
    ring_trigger_pending_ = true;
    ring_trigger_tag_ = extra_tag;
    return true;
}

bool BattleFrameRecorder::capture_still(
        std::uint32_t manual_flags,
        int burst_count
)
{
    if (config_.mode != RecordMode::STILL || !running_.load(std::memory_order_acquire) || !still_sample_) {
        return false;
    }
    const int count = (std::max)(1, burst_count);
    for (int i = 0; i < count; ++i) {
        const auto start_tp = std::chrono::steady_clock::now();
        ScreenshotFrame frame = screenshot_.immediate_capture();
        const auto done_tp = std::chrono::steady_clock::now();
        if (frame.empty()) {
            set_error("capture_still received empty frame.");
            return false;
        }

        bool res_changed = false;
        if (!validate_resolution(frame, still_sample_->width, still_sample_->height, res_changed)) {
            if (res_changed) {
                resolution_changed_.store(true, std::memory_order_release);
                still_sample_->resolution_changed = true;
            }
            return false;
        }

        const auto cap_us = std::chrono::duration_cast<std::chrono::microseconds>(done_tp - start_tp).count();
        const auto epoch_us = std::chrono::duration_cast<std::chrono::microseconds>(
                start_tp.time_since_epoch()
        ).count();
        PacedFrame pf;
        pf.seq = total_ticks_.fetch_add(1, std::memory_order_relaxed);
        pf.scheduled_us = epoch_us;
        pf.capture_start_us = epoch_us;
        pf.capture_done_us = epoch_us + cap_us;
        pf.jitter_us = 0;
        pf.dropped_before = 0;
        pf.duplicate_of_prev = false;
        pf.frame = std::move(frame);

        last_capture_ms_.store(static_cast<double>(cap_us) / 1000.0, std::memory_order_relaxed);
        const std::uint32_t combined_flags =
                manual_flags | pending_manual_flags_.exchange(0, std::memory_order_acq_rel);
        (void)append_frame_to_sample(*still_sample_, pf, combined_flags, false);

        if (still_sample_->writer) {
            std::lock_guard<std::mutex> lock(mutex_);
            cached_writer_stats_ = still_sample_->writer->stats();
        }
#ifdef BAAS_ENABLE_MCAP_RECORDER
        else if (still_sample_->mcap_writer) {
            const McapRos2WriterStats ms = still_sample_->mcap_writer->stats();
            std::lock_guard<std::mutex> lock(mutex_);
            cached_writer_stats_.queued_frames = ms.queued_frames;
            cached_writer_stats_.in_flight_bytes = ms.in_flight_bytes;
            cached_writer_stats_.written_frames = ms.written_frames;
            cached_writer_stats_.dropped_frames = ms.dropped_frames;
            cached_writer_stats_.write_errors = ms.write_errors;
            cached_writer_stats_.bytes_written = ms.bytes_written;
            cached_writer_stats_.last_error = ms.last_error;
        }
#endif
    }
    return true;
}

bool BattleFrameRecorder::is_running() const noexcept
{
    return running_.load(std::memory_order_acquire);
}

RecorderLiveStatus BattleFrameRecorder::status() const
{
    RecorderLiveStatus st;
    st.running = running_.load(std::memory_order_acquire);
    st.paused = paused_.load(std::memory_order_acquire);
    st.resolution_changed = resolution_changed_.load(std::memory_order_acquire);
    st.total_ticks = total_ticks_.load(std::memory_order_relaxed);
    st.unique_png_enqueued = unique_enqueued_.load(std::memory_order_relaxed);
    st.duplicate_ticks = duplicate_ticks_.load(std::memory_order_relaxed);
    st.writer_dropped_frames = writer_dropped_.load(std::memory_order_relaxed);
    st.clips_saved = clips_saved_.load(std::memory_order_relaxed);
    st.last_capture_ms = last_capture_ms_.load(std::memory_order_relaxed);
    st.last_jitter_ms = last_jitter_ms_.load(std::memory_order_relaxed);

    if (stream_) {
        const PacedStreamStats pstats = stream_->stats();
        st.pacing_dropped_slots = pstats.dropped_slots + pstats.queue_overflow_drops;
        if (!pstats.last_error.empty()) {
            st.last_error = pstats.last_error;
        }
    }

    {
        std::lock_guard<std::mutex> lock(mutex_);
        st.unique_png_written = cached_writer_stats_.written_frames;
        st.write_errors = cached_writer_stats_.write_errors;
        st.queued_png_frames = cached_writer_stats_.queued_frames;
        st.in_flight_bytes = cached_writer_stats_.in_flight_bytes;
        st.ring_buffered_frames = ring_buffered_count_;
        if (!last_error_.empty()) {
            st.last_error = last_error_;
        } else if (st.last_error.empty() && !cached_writer_stats_.last_error.empty()) {
            st.last_error = cached_writer_stats_.last_error;
        }
    }
    return st;
}

std::vector<FinalizedSampleSummary> BattleFrameRecorder::finalized_samples() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return finalized_;
}

std::unique_ptr<BattleFrameRecorder::ActiveSample> BattleFrameRecorder::open_sample(
        const std::string& sample_id,
        const std::string& extra_tag
)
{
    auto sample = std::make_unique<ActiveSample>();
    sample->sample_id = sample_id;
    sample->sample_dir = config_.dataset_root / "samples" / sample_id;
    sample->frames_dir = sample->sample_dir / "frames";
    sample->extra_tag = extra_tag;
    sample->start_epoch_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::system_clock::now().time_since_epoch()
    ).count();

    std::filesystem::create_directories(sample->sample_dir);
    sample->journal.open(sample->sample_dir / "timeline.journal", 30);

    if (config_.storage_format == StorageFormat::MCAP) {
#ifdef BAAS_ENABLE_MCAP_RECORDER
        McapRos2WriterConfig wcfg;
        wcfg.mcap_path = sample->sample_dir / (sample_id + "_0.mcap");
        wcfg.metadata_yaml_path = sample->sample_dir / "metadata.yaml";
        wcfg.worker_threads = config_.writer_threads;
        wcfg.max_buffer_bytes = config_.max_buffer_mb * 1024ULL * 1024ULL;
        wcfg.png_compression = config_.png_compression;
        sample->mcap_writer = std::make_unique<McapRos2Writer>(std::move(wcfg));
        sample->mcap_writer->start();
#else
        throw ValueError("BattleFrameRecorder: MCAP storage requires building with BUILD_BAAS_TOOLS=ON.");
#endif
    } else {
        std::filesystem::create_directories(sample->frames_dir);
        AsyncPngWriterConfig wcfg;
        wcfg.worker_threads = config_.writer_threads;
        wcfg.max_buffer_bytes = config_.max_buffer_mb * 1024ULL * 1024ULL;
        wcfg.png_compression = config_.png_compression;
        sample->writer = std::make_unique<AsyncPngWriter>(wcfg);
        sample->writer->start();
    }
    return sample;
}

bool BattleFrameRecorder::validate_resolution(
        const ScreenshotFrame& frame,
        int& expected_w,
        int& expected_h,
        bool& out_res_changed
)
{
    out_res_changed = false;
    const int w = frame.native_width();
    const int h = frame.native_height();

    if (config_.enforce_720p) {
        if (w != kRequiredWidth || h != kRequiredHeight) {
            if (expected_w == 0 && expected_h == 0) {
                set_error(
                        "Emulator resolution must be 1280x720 for battle recording, got " +
                        std::to_string(w) + "x" + std::to_string(h)
                );
            } else {
                out_res_changed = true;
                set_error(
                        "Resolution changed mid-recording from 1280x720 to " +
                        std::to_string(w) + "x" + std::to_string(h) +
                        "; sealing current sample."
                );
            }
            return false;
        }
    }

    if (expected_w == 0 && expected_h == 0) {
        expected_w = w;
        expected_h = h;
        return true;
    }

    if (w != expected_w || h != expected_h) {
        out_res_changed = true;
        set_error(
                "Resolution changed mid-recording from " +
                std::to_string(expected_w) + "x" + std::to_string(expected_h) +
                " to " + std::to_string(w) + "x" + std::to_string(h) +
                "; sealing current sample."
        );
        return false;
    }
    return true;
}

bool BattleFrameRecorder::append_frame_to_sample(
        ActiveSample& sample,
        const PacedFrame& paced,
        std::uint32_t manual_flags,
        bool allow_dedup
)
{
    TimelineJournalRecord rec;
    rec.scheduled_us = paced.scheduled_us;
    rec.capture_start_us = paced.capture_start_us;
    rec.capture_done_us = paced.capture_done_us;
    rec.jitter_us = paced.jitter_us;
    rec.manual_flags = manual_flags;
    rec.dropped_before = paced.dropped_before;
    rec.frame_width = static_cast<std::uint32_t>(paced.frame.native_width());
    rec.frame_height = static_cast<std::uint32_t>(paced.frame.native_height());

    if (!sample.has_first_capture_us) {
        sample.has_first_capture_us = true;
        sample.first_capture_start_us = paced.capture_start_us;
    }

    if (allow_dedup && paced.duplicate_of_prev && sample.last_written_frame_id >= 0) {
        rec.ref_frame = sample.last_written_frame_id;
        rec.record_flags = kRecordFlagExactDup;
        ++sample.duplicate_count;
        duplicate_ticks_.fetch_add(1, std::memory_order_relaxed);
    } else {
        const std::int32_t entity_id = sample.next_entity_frame_id;
        bool enqueued = false;
        if (config_.storage_format == StorageFormat::MCAP) {
#ifdef BAAS_ENABLE_MCAP_RECORDER
            const std::int64_t rel_us = (std::max)(std::int64_t(0), paced.capture_start_us - sample.first_capture_start_us);
            const std::uint64_t log_time_ns = static_cast<std::uint64_t>(sample.start_epoch_ns + rel_us * 1000LL);
            enqueued = sample.mcap_writer && sample.mcap_writer->try_enqueue(entity_id, log_time_ns, paced.frame);
#endif
        } else {
            const std::filesystem::path png_path = sample.frames_dir / format_frame_filename(entity_id);
            enqueued = sample.writer && sample.writer->try_enqueue(png_path, paced.frame);
        }

        if (enqueued) {
            rec.ref_frame = entity_id;
            rec.record_flags = 0;
            sample.last_written_frame_id = entity_id;
            ++sample.next_entity_frame_id;
            ++sample.unique_enqueued;
            unique_enqueued_.fetch_add(1, std::memory_order_relaxed);
        } else {
            rec.ref_frame = -1;
            rec.record_flags = kRecordFlagWriterDropped;
            ++sample.writer_dropped;
            writer_dropped_.fetch_add(1, std::memory_order_relaxed);
        }
    }

    sample.records.push_back(rec);
    sample.journal.append(rec);
    return true;
}

FinalizedSampleSummary BattleFrameRecorder::finalize_sample(std::unique_ptr<ActiveSample> sample)
{
    if (sample->writer) {
        sample->writer->drain();
    }
#ifdef BAAS_ENABLE_MCAP_RECORDER
    if (sample->mcap_writer) {
        sample->mcap_writer->drain();
    }
#endif
    sample->journal.close();

    const FinalizedSampleSummary summary = compute_summary_from_records(
            sample->sample_id,
            sample->sample_dir,
            sample->records,
            sample->width,
            sample->height,
            sample->resolution_changed,
            false
    );

    std::vector<std::string> tags = config_.scene_tags;
    if (!sample->extra_tag.empty()) {
        tags.push_back(sample->extra_tag);
    }

    const std::uint64_t denom_slots = summary.frame_count + summary.pacing_dropped_slots;
    const double miss_rate = denom_slots > 0
            ? static_cast<double>(summary.pacing_dropped_slots) / static_cast<double>(denom_slots)
            : 0.0;
    const double dup_rate = summary.frame_count > 0
            ? static_cast<double>(summary.duplicate_count) / static_cast<double>(summary.frame_count)
            : 0.0;
    const std::string created_at = current_iso8601_local();

    if (config_.storage_format == StorageFormat::MCAP) {
#ifdef BAAS_ENABLE_MCAP_RECORDER
        const std::string mcap_filename = summary.sample_id + "_0.mcap";
        const std::int64_t duration_ns = sample->records.size() >= 2 &&
                sample->records.back().capture_start_us >= sample->records.front().capture_start_us
                ? (sample->records.back().capture_start_us - sample->records.front().capture_start_us) * 1000LL
                : 0;

        baas::recording::v1::SampleMetadata sm;
        sm.set_schema_version(2u);
        sm.set_sample_id(summary.sample_id);
        sm.set_source("baas_battle_collector");
        sm.set_capture_mode(record_mode_to_string(config_.mode));
        sm.set_server(config_.server);
        sm.set_language(config_.language);
        sm.set_emulator(config_.emulator);
        sm.set_screenshot_method(config_.screenshot_method);
        sm.set_is_lossy(config_.is_lossy);
        sm.set_width(static_cast<std::uint32_t>(summary.width));
        sm.set_height(static_cast<std::uint32_t>(summary.height));
        sm.set_target_fps(config_.target_fps);
        sm.set_actual_fps(summary.actual_fps);
        sm.set_frame_count(summary.frame_count);
        sm.set_unique_png_count(summary.unique_png_count);
        sm.set_duplicate_count(summary.duplicate_count);
        sm.set_duplicate_rate(dup_rate);
        sm.set_pacing_dropped_slots(summary.pacing_dropped_slots);
        sm.set_deadline_miss_rate(miss_rate);
        sm.set_writer_dropped_count(summary.writer_dropped_count);
        sm.set_capture_latency_p50_ms(summary.capture_p50_ms);
        sm.set_capture_latency_p95_ms(summary.capture_p95_ms);
        sm.set_jitter_p95_ms(summary.jitter_p95_ms);
        sm.set_dedup_exact(config_.dedup_exact);
        sm.set_resolution_changed(summary.resolution_changed);
        sm.set_recovered(false);
        sm.set_battle_type(config_.battle_type);
        sm.set_slot_count(static_cast<std::uint32_t>(config_.slot_count));
        sm.set_max_cost(config_.max_cost);
        sm.set_boss(config_.boss);
        sm.set_graphics_quality(config_.graphics_quality);
        sm.set_graphics_bloom(config_.graphics_bloom);
        sm.set_game_fps(static_cast<std::uint32_t>(config_.game_fps));
        for (const auto& member : config_.formation) {
            sm.add_formation(member);
        }
        for (const auto& tag : tags) {
            sm.add_scene_tags(tag);
        }
        sm.set_created_at(created_at);
        sm.set_collector_commit(config_.collector_commit);
        sm.set_mcap_filename(mcap_filename);
        sm.set_start_epoch_ns(sample->start_epoch_ns);
        sm.set_duration_ns(duration_ns);

        baas::recording::v1::TimelineIndex tl;
        tl.set_schema_version(2u);
        tl.set_frame_count(static_cast<std::uint64_t>(sample->records.size()));
        const int n_int = static_cast<int>(sample->records.size());
        tl.mutable_scheduled_us()->Reserve(n_int);
        tl.mutable_capture_start_us()->Reserve(n_int);
        tl.mutable_capture_done_us()->Reserve(n_int);
        tl.mutable_jitter_us()->Reserve(n_int);
        tl.mutable_ref_frame()->Reserve(n_int);
        tl.mutable_manual_flags()->Reserve(n_int);
        tl.mutable_dropped_before()->Reserve(n_int);
        tl.mutable_record_flags()->Reserve(n_int);
        for (const auto& r : sample->records) {
            tl.add_scheduled_us(r.scheduled_us);
            tl.add_capture_start_us(r.capture_start_us);
            tl.add_capture_done_us(r.capture_done_us);
            tl.add_jitter_us(r.jitter_us);
            tl.add_ref_frame(r.ref_frame);
            tl.add_manual_flags(r.manual_flags);
            tl.add_dropped_before(r.dropped_before);
            tl.add_record_flags(r.record_flags);
        }

        if (sample->mcap_writer) {
            sample->mcap_writer->seal(sm, tl);
        }

        std::error_code ec;
        std::filesystem::remove(sample->sample_dir / "timeline.journal", ec);

        baas::recording::v1::DatasetSampleEntry idx_entry;
        idx_entry.set_sample_id(summary.sample_id);
        idx_entry.set_relative_path("samples/" + summary.sample_id);
        idx_entry.set_mcap_filename(mcap_filename);
        idx_entry.set_storage_format("mcap");
        idx_entry.set_capture_mode(record_mode_to_string(config_.mode));
        idx_entry.set_server(config_.server);
        idx_entry.set_language(config_.language);
        idx_entry.set_screenshot_method(config_.screenshot_method);
        idx_entry.set_width(static_cast<std::uint32_t>(summary.width));
        idx_entry.set_height(static_cast<std::uint32_t>(summary.height));
        idx_entry.set_target_fps(config_.target_fps);
        idx_entry.set_frame_count(summary.frame_count);
        idx_entry.set_unique_png_count(summary.unique_png_count);
        for (const auto& tag : tags) {
            idx_entry.add_scene_tags(tag);
        }
        idx_entry.set_recovered(false);
        idx_entry.set_has_labels_pb(std::filesystem::exists(sample->sample_dir / "labels.pb"));
        McapDatasetTools::upsert_dataset_index_pb_atomic(config_.dataset_root, idx_entry);
#endif
        return summary;
    }

    const std::filesystem::path timeline_dir = sample->sample_dir / "timeline";
    TimelineJournal::compile_to_npy(sample->records, timeline_dir);

    nlohmann::json meta = {
        {"schema_version", 1},
        {"sample_id", summary.sample_id},
        {"source", "baas_battle_collector"},
        {"capture_mode", record_mode_to_string(config_.mode)},
        {"server", config_.server},
        {"language", config_.language},
        {"emulator", config_.emulator},
        {"screenshot_method", config_.screenshot_method},
        {"is_lossy", config_.is_lossy},
        {"resolution", {summary.width, summary.height}},
        {"target_fps", config_.target_fps},
        {"actual_fps", summary.actual_fps},
        {"frame_count", summary.frame_count},
        {"unique_png_count", summary.unique_png_count},
        {"duplicate_count", summary.duplicate_count},
        {"duplicate_rate", dup_rate},
        {"pacing_dropped_slots", summary.pacing_dropped_slots},
        {"deadline_miss_rate", miss_rate},
        {"writer_dropped_count", summary.writer_dropped_count},
        {"capture_latency_p50_ms", summary.capture_p50_ms},
        {"capture_latency_p95_ms", summary.capture_p95_ms},
        {"jitter_p95_ms", summary.jitter_p95_ms},
        {"dedup_exact", config_.dedup_exact},
        {"resolution_changed", summary.resolution_changed},
        {"recovered", false},
        {"battle_type", config_.battle_type},
        {"slot_count", config_.slot_count},
        {"max_cost", config_.max_cost},
        {"boss", config_.boss},
        {"graphics", {
            {"quality", config_.graphics_quality},
            {"bloom", config_.graphics_bloom},
            {"game_fps", config_.game_fps}
        }},
        {"formation", config_.formation},
        {"scene_tags", tags},
        {"created_at", created_at},
        {"collector_commit", config_.collector_commit}
    };

    TimelineJournal::write_json_atomic(sample->sample_dir / "sample_meta.json", meta);

    // Journal is safely compiled into timeline/*.npy; remove transient journal file.
    std::error_code ec;
    std::filesystem::remove(sample->sample_dir / "timeline.journal", ec);

    nlohmann::json manifest_entry = {
        {"sample_id", summary.sample_id},
        {"relative_path", "samples/" + summary.sample_id},
        {"capture_mode", record_mode_to_string(config_.mode)},
        {"server", config_.server},
        {"language", config_.language},
        {"screenshot_method", config_.screenshot_method},
        {"resolution", {summary.width, summary.height}},
        {"target_fps", config_.target_fps},
        {"frame_count", summary.frame_count},
        {"unique_png_count", summary.unique_png_count},
        {"scene_tags", tags}
    };
    TimelineJournal::upsert_dataset_manifest_atomic(config_.dataset_root, manifest_entry);

    return summary;
}

void BattleFrameRecorder::run_session_loop()
{
    std::unique_ptr<ActiveSample> sample;
    const auto session_start = std::chrono::steady_clock::now();
    const bool has_duration = config_.duration_sec > 0.0;
    const auto duration_limit = std::chrono::duration_cast<std::chrono::steady_clock::duration>(
            std::chrono::duration<double>(config_.duration_sec)
    );

    try {
        while (true) {
            if (has_duration &&
                !stop_requested_.load(std::memory_order_acquire) &&
                (std::chrono::steady_clock::now() - session_start) >= duration_limit) {
                stop_requested_.store(true, std::memory_order_release);
                if (stream_) {
                    stream_->stop();
                }
            }

            PacedFrame paced;
            if (!stream_->pop_frame(paced, std::chrono::milliseconds(50))) {
                if (stop_requested_.load(std::memory_order_acquire) || !stream_->is_running()) {
                    break;
                }
                continue;
            }

            if (paused_.load(std::memory_order_acquire)) {
                continue;
            }

            if (!sample) {
                int w = 0;
                int h = 0;
                bool res_changed = false;
                if (!validate_resolution(paced.frame, w, h, res_changed)) {
                    stop_requested_.store(true, std::memory_order_release);
                    stream_->stop();
                    break;
                }
                sample = open_sample(config_.sample_id, "");
                sample->width = w;
                sample->height = h;
            } else {
                bool res_changed = false;
                if (!validate_resolution(paced.frame, sample->width, sample->height, res_changed)) {
                    if (res_changed) {
                        resolution_changed_.store(true, std::memory_order_release);
                        sample->resolution_changed = true;
                        TimelineJournalRecord marker{};
                        marker.scheduled_us = paced.scheduled_us;
                        marker.capture_start_us = paced.capture_start_us;
                        marker.capture_done_us = paced.capture_done_us;
                        marker.jitter_us = paced.jitter_us;
                        marker.ref_frame = -1;
                        marker.record_flags = kRecordFlagResChanged;
                        marker.frame_width = static_cast<std::uint32_t>(paced.frame.native_width());
                        marker.frame_height = static_cast<std::uint32_t>(paced.frame.native_height());
                        sample->records.push_back(marker);
                        sample->journal.append(marker);
                    }
                    stop_requested_.store(true, std::memory_order_release);
                    stream_->stop();
                    break;
                }
            }

            total_ticks_.fetch_add(1, std::memory_order_relaxed);
            last_capture_ms_.store(
                    static_cast<double>(paced.capture_done_us - paced.capture_start_us) / 1000.0,
                    std::memory_order_relaxed
            );
            last_jitter_ms_.store(
                    static_cast<double>(paced.jitter_us) / 1000.0,
                    std::memory_order_relaxed
            );

            const std::uint32_t manual_flags =
                    pending_manual_flags_.exchange(0, std::memory_order_acq_rel);
            (void)append_frame_to_sample(*sample, paced, manual_flags, config_.dedup_exact);

            if (sample->writer) {
                std::lock_guard<std::mutex> lock(mutex_);
                cached_writer_stats_ = sample->writer->stats();
            }
#ifdef BAAS_ENABLE_MCAP_RECORDER
            else if (sample->mcap_writer) {
                const McapRos2WriterStats ms = sample->mcap_writer->stats();
                std::lock_guard<std::mutex> lock(mutex_);
                cached_writer_stats_.queued_frames = ms.queued_frames;
                cached_writer_stats_.in_flight_bytes = ms.in_flight_bytes;
                cached_writer_stats_.written_frames = ms.written_frames;
                cached_writer_stats_.dropped_frames = ms.dropped_frames;
                cached_writer_stats_.write_errors = ms.write_errors;
                cached_writer_stats_.bytes_written = ms.bytes_written;
                cached_writer_stats_.last_error = ms.last_error;
            }
#endif
        }
    } catch (const std::exception& ex) {
        set_error(ex.what());
    } catch (...) {
        set_error("Unknown exception in session dispatch loop.");
    }

    if (sample && !sample->records.empty()) {
        const FinalizedSampleSummary summary = finalize_sample(std::move(sample));
        std::lock_guard<std::mutex> lock(mutex_);
        finalized_.push_back(summary);
    } else if (sample) {
        sample->journal.close();
        if (sample->writer) {
            sample->writer->drain();
        }
#ifdef BAAS_ENABLE_MCAP_RECORDER
        if (sample->mcap_writer) {
            sample->mcap_writer->abort();
        }
#endif
        std::error_code ec;
        std::filesystem::remove_all(sample->sample_dir, ec);
    }

    running_.store(false, std::memory_order_release);
}

void BattleFrameRecorder::run_ring_clip_loop()
{
    const std::size_t pre_capacity = (std::max)(
            std::size_t(1),
            static_cast<std::size_t>(
                    std::ceil((std::max)(1.0, config_.target_fps) * (std::max)(0.2, config_.ring_pre_sec))
            )
    );
    const std::size_t post_target = (std::max)(
            std::size_t(1),
            static_cast<std::size_t>(
                    std::ceil((std::max)(1.0, config_.target_fps) * (std::max)(0.2, config_.ring_post_sec))
            )
    );

    std::deque<RingEntry> ring;
    std::unique_ptr<ActiveSample> active_clip;
    std::size_t post_remaining = 0;
    std::uint32_t clip_index = 0;
    int expected_w = 0;
    int expected_h = 0;

    try {
        while (true) {
            PacedFrame paced;
            if (!stream_->pop_frame(paced, std::chrono::milliseconds(50))) {
                if (stop_requested_.load(std::memory_order_acquire) || !stream_->is_running()) {
                    break;
                }
                continue;
            }

            if (paused_.load(std::memory_order_acquire)) {
                continue;
            }

            bool res_changed = false;
            if (!validate_resolution(paced.frame, expected_w, expected_h, res_changed)) {
                if (res_changed) {
                    resolution_changed_.store(true, std::memory_order_release);
                    if (active_clip) {
                        active_clip->resolution_changed = true;
                    }
                }
                stop_requested_.store(true, std::memory_order_release);
                stream_->stop();
                break;
            }

            // Reuse previous ring entry's ScreenshotFrame handle on exact duplicate to save ~50% pool RAM.
            if (config_.dedup_exact && paced.duplicate_of_prev && !ring.empty()) {
                paced.frame = ring.back().paced.frame;
            }

            total_ticks_.fetch_add(1, std::memory_order_relaxed);
            last_capture_ms_.store(
                    static_cast<double>(paced.capture_done_us - paced.capture_start_us) / 1000.0,
                    std::memory_order_relaxed
            );
            last_jitter_ms_.store(
                    static_cast<double>(paced.jitter_us) / 1000.0,
                    std::memory_order_relaxed
            );

            const std::uint32_t manual_flags =
                    pending_manual_flags_.exchange(0, std::memory_order_acq_rel);

            ring.push_back(RingEntry{paced, manual_flags});
            while (ring.size() > pre_capacity) {
                ring.pop_front();
            }

            bool start_new_clip = false;
            std::string clip_tag;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                ring_buffered_count_ = ring.size();
                if (!active_clip && ring_trigger_pending_) {
                    start_new_clip = true;
                    clip_tag = ring_trigger_tag_;
                    ring_trigger_pending_ = false;
                    ring_trigger_tag_.clear();
                }
            }

            if (start_new_clip) {
                std::ostringstream id_ss;
                id_ss << config_.sample_id << "_clip_" << std::setw(3) << std::setfill('0') << (++clip_index);
                active_clip = open_sample(id_ss.str(), clip_tag);
                active_clip->width = expected_w;
                active_clip->height = expected_h;

                // Flush pre-trigger lookback window; force first frame to materialize a PNG.
                for (std::size_t i = 0; i < ring.size(); ++i) {
                    const bool allow_dedup = config_.dedup_exact && (i > 0);
                    (void)append_frame_to_sample(
                            *active_clip,
                            ring[i].paced,
                            ring[i].manual_flags,
                            allow_dedup
                    );
                }
                post_remaining = post_target;
            } else if (active_clip) {
                (void)append_frame_to_sample(*active_clip, paced, manual_flags, config_.dedup_exact);
                if (post_remaining > 0) {
                    --post_remaining;
                }
                if (active_clip->writer) {
                    std::lock_guard<std::mutex> lock(mutex_);
                    cached_writer_stats_ = active_clip->writer->stats();
                }
#ifdef BAAS_ENABLE_MCAP_RECORDER
                else if (active_clip->mcap_writer) {
                    const McapRos2WriterStats ms = active_clip->mcap_writer->stats();
                    std::lock_guard<std::mutex> lock(mutex_);
                    cached_writer_stats_.queued_frames = ms.queued_frames;
                    cached_writer_stats_.in_flight_bytes = ms.in_flight_bytes;
                    cached_writer_stats_.written_frames = ms.written_frames;
                    cached_writer_stats_.dropped_frames = ms.dropped_frames;
                    cached_writer_stats_.write_errors = ms.write_errors;
                    cached_writer_stats_.bytes_written = ms.bytes_written;
                    cached_writer_stats_.last_error = ms.last_error;
                }
#endif
                if (post_remaining == 0) {
                    const FinalizedSampleSummary summary = finalize_sample(std::move(active_clip));
                    clips_saved_.fetch_add(1, std::memory_order_relaxed);
                    std::lock_guard<std::mutex> lock(mutex_);
                    finalized_.push_back(summary);
                }
            }
        }
    } catch (const std::exception& ex) {
        set_error(ex.what());
    } catch (...) {
        set_error("Unknown exception in ring_clip dispatch loop.");
    }

    if (active_clip && !active_clip->records.empty()) {
        const FinalizedSampleSummary summary = finalize_sample(std::move(active_clip));
        clips_saved_.fetch_add(1, std::memory_order_relaxed);
        std::lock_guard<std::mutex> lock(mutex_);
        finalized_.push_back(summary);
    }

    running_.store(false, std::memory_order_release);
}

FinalizedSampleSummary BattleFrameRecorder::recover_sample(
        const std::filesystem::path& dataset_root,
        const std::filesystem::path& sample_dir
)
{
    const std::filesystem::path journal_path = sample_dir / "timeline.journal";
    if (!std::filesystem::exists(journal_path)) {
        throw PathError("BattleFrameRecorder::recover_sample: journal not found: " + journal_path.string());
    }

    std::vector<TimelineJournalRecord> records = TimelineJournal::read_all(journal_path);
    const std::filesystem::path frames_dir = sample_dir / "frames";

    // Index existing non-empty PNG frame indices once (O(U) scan + O(1) lookup, zero per-record stat/formatting).
    std::unordered_set<std::int32_t> valid_png_ids;
    if (std::filesystem::exists(frames_dir)) {
        for (const auto& entry : std::filesystem::directory_iterator(frames_dir)) {
            std::error_code ec;
            if (!entry.is_regular_file(ec) || entry.file_size(ec) == 0) {
                continue;
            }
            const std::filesystem::path p = entry.path();
            if (p.extension() != ".png") {
                continue;
            }
            const std::string stem = p.stem().string();
            try {
                std::size_t pos = 0;
                const int parsed = std::stoi(stem, &pos);
                if (pos == stem.size() && parsed >= 0) {
                    valid_png_ids.insert(static_cast<std::int32_t>(parsed));
                }
            } catch (const std::exception&) {
            }
        }
    }

    int width = 0;
    int height = 0;
    bool res_changed = false;
    for (auto& rec : records) {
        if (width == 0 && rec.frame_width > 0) {
            width = static_cast<int>(rec.frame_width);
            height = static_cast<int>(rec.frame_height);
        }
        if ((rec.record_flags & kRecordFlagResChanged) != 0) {
            res_changed = true;
        }
        if (rec.ref_frame >= 0 && !valid_png_ids.contains(rec.ref_frame)) {
            rec.ref_frame = -1;
            rec.record_flags |= kRecordFlagWriterDropped;
        }
    }

    const std::string sample_id = sample_dir.filename().string();
    TimelineJournal::compile_to_npy(records, sample_dir / "timeline");

    const FinalizedSampleSummary summary = compute_summary_from_records(
            sample_id,
            sample_dir,
            records,
            width,
            height,
            res_changed,
            true
    );

    nlohmann::json meta = {
        {"schema_version", 1},
        {"sample_id", summary.sample_id},
        {"source", "baas_battle_collector"},
        {"capture_mode", "recovered"},
        {"resolution", {summary.width, summary.height}},
        {"actual_fps", summary.actual_fps},
        {"frame_count", summary.frame_count},
        {"unique_png_count", summary.unique_png_count},
        {"duplicate_count", summary.duplicate_count},
        {"pacing_dropped_slots", summary.pacing_dropped_slots},
        {"writer_dropped_count", summary.writer_dropped_count},
        {"capture_latency_p50_ms", summary.capture_p50_ms},
        {"capture_latency_p95_ms", summary.capture_p95_ms},
        {"jitter_p95_ms", summary.jitter_p95_ms},
        {"resolution_changed", summary.resolution_changed},
        {"recovered", true},
        {"created_at", current_iso8601_local()}
    };
    TimelineJournal::write_json_atomic(sample_dir / "sample_meta.json", meta);

    std::error_code ec;
    std::filesystem::remove(journal_path, ec);

    nlohmann::json manifest_entry = {
        {"sample_id", summary.sample_id},
        {"relative_path", "samples/" + summary.sample_id},
        {"capture_mode", "recovered"},
        {"resolution", {summary.width, summary.height}},
        {"frame_count", summary.frame_count},
        {"unique_png_count", summary.unique_png_count},
        {"recovered", true}
    };
    TimelineJournal::upsert_dataset_manifest_atomic(dataset_root, manifest_entry);
    return summary;
}

void BattleFrameRecorder::set_error(const std::string& message)
{
    std::lock_guard<std::mutex> lock(mutex_);
    last_error_ = message;
}

BAAS_NAMESPACE_END
