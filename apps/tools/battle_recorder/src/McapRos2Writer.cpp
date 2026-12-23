#include "McapRos2Writer.h"

#include <algorithm>
#include <cstddef>
#include <exception>
#include <stdexcept>
#include <utility>

#define MCAP_IMPLEMENTATION
#include <mcap/reader.hpp>
#include <mcap/writer.hpp>
#include <opencv2/imgcodecs.hpp>

#include "BAASExceptions.h"
#include "McapDatasetTools.h"
#include "Ros2CdrEncoder.h"

BAAS_NAMESPACE_BEGIN

namespace {

constexpr std::uint64_t kMcapMessageRecordHeaderBytes = 31u;

class TrackingFileWriter final : public mcap::IWritable {
public:
    ~TrackingFileWriter() override
    {
        end();
    }

    void open(const std::filesystem::path& path)
    {
        end();
        if (path.has_parent_path()) {
            std::filesystem::create_directories(path.parent_path());
        }
        ofs_.open(path, std::ios::binary | std::ios::trunc);
        if (!ofs_.is_open()) {
            throw PathError("TrackingFileWriter: failed to open MCAP file for writing: " + path.string());
        }
        size_ = 0;
        last_write_offset_ = 0;
        last_write_size_ = 0;
        last_chunk_records_offset_ = 0;
        last_chunk_records_size_ = 0;
    }

    void handleWrite(const std::byte* data, std::uint64_t size) override
    {
        if (!ofs_.is_open()) {
            throw std::runtime_error("TrackingFileWriter: stream is not open.");
        }
        last_write_offset_ = size_;
        last_write_size_ = size;
        if (size > 0u) {
            ofs_.write(reinterpret_cast<const char*>(data), static_cast<std::streamsize>(size));
            if (!ofs_.good()) {
                throw std::runtime_error("TrackingFileWriter: failed writing MCAP bytes.");
            }
            size_ += size;
        }
    }

    void flush() override
    {
        // McapWriter::write(Chunk) invokes flush() immediately after writing chunk.records.
        last_chunk_records_offset_ = last_write_offset_;
        last_chunk_records_size_ = last_write_size_;
        if (ofs_.is_open()) {
            ofs_.flush();
        }
    }

    void end() override
    {
        if (ofs_.is_open()) {
            ofs_.flush();
            ofs_.close();
        }
    }

    [[nodiscard]] std::uint64_t size() const override
    {
        return size_;
    }

    [[nodiscard]] std::uint64_t last_chunk_records_offset() const noexcept
    {
        return last_chunk_records_offset_;
    }

    [[nodiscard]] std::uint64_t last_chunk_records_size() const noexcept
    {
        return last_chunk_records_size_;
    }

private:
    std::ofstream ofs_;
    std::uint64_t size_ = 0;
    std::uint64_t last_write_offset_ = 0;
    std::uint64_t last_write_size_ = 0;
    std::uint64_t last_chunk_records_offset_ = 0;
    std::uint64_t last_chunk_records_size_ = 0;
};

struct PendingChunkMsg {
    std::int32_t entity_id = -1;
    std::uint64_t cdr_size = 0;
    std::size_t png_offset_in_cdr = 0;
    std::uint32_t png_length = 0;
    std::uint64_t log_time_ns = 0;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
};

} // namespace

struct McapRos2Writer::Impl {
    TrackingFileWriter sink;
    mcap::McapWriter writer;
    mcap::ChannelId image_channel_id = 0;
    std::vector<PendingChunkMsg> pending_chunk_msgs;
};

McapRos2Writer::McapRos2Writer(McapRos2WriterConfig config)
    : config_(std::move(config)),
      impl_(std::make_unique<Impl>())
{
    if (config_.worker_threads == 0) {
        config_.worker_threads = 1;
    }
    if (config_.max_buffer_bytes == 0) {
        config_.max_buffer_bytes = 64ULL * 1024ULL * 1024ULL;
    }
    config_.png_compression = std::clamp(config_.png_compression, 0, 9);
    if (config_.chunk_size_bytes < 512ULL * 1024ULL) {
        config_.chunk_size_bytes = 512ULL * 1024ULL;
    }
}

McapRos2Writer::~McapRos2Writer()
{
    if (opened_ && !sealed_) {
        abort();
    } else {
        drain();
    }
}

void McapRos2Writer::open_direct()
{
    std::lock_guard<std::mutex> lock(mcap_mutex_);
    if (opened_) {
        return;
    }

    impl_->sink.open(config_.mcap_path);
    mcap::McapWriterOptions opts("ros2");
    opts.compression = mcap::Compression::None;
    opts.noChunking = false;
    opts.chunkSize = config_.chunk_size_bytes;
    opts.noMessageIndex = false;
    opts.noChunkIndex = false;
    opts.noAttachmentIndex = false;
    opts.noSummary = false;
    opts.library = "baas_battle_collector";

    impl_->writer.open(impl_->sink, opts);

    mcap::Schema image_schema(
            "sensor_msgs/msg/CompressedImage",
            "ros2msg",
            Ros2CdrEncoder::compressed_image_ros2msg_schema()
    );
    impl_->writer.addSchema(image_schema);

    mcap::Channel image_channel(
            config_.image_topic,
            "cdr",
            image_schema.id,
            {{"offered_qos_profiles", ""}}
    );
    impl_->writer.addChannel(image_channel);
    impl_->image_channel_id = image_channel.id;

    next_commit_entity_id_ = 0;
    reorder_buffer_.clear();
    entity_locations_.clear();
    impl_->pending_chunk_msgs.clear();
    opened_ = true;
    sealed_ = false;
}

void McapRos2Writer::start()
{
    open_direct();

    std::lock_guard<std::mutex> lock(queue_mutex_);
    if (workers_started_) {
        return;
    }
    stopping_ = false;
    workers_started_ = true;
    workers_.reserve(config_.worker_threads);
    for (std::size_t i = 0; i < config_.worker_threads; ++i) {
        workers_.emplace_back(&McapRos2Writer::worker_loop, this);
    }
}

bool McapRos2Writer::try_enqueue(
        std::int32_t entity_id,
        std::uint64_t log_time_ns,
        const ScreenshotFrame& frame
)
{
    if (frame.empty() || entity_id < 0) {
        return false;
    }
    const cv::Mat& native = frame.native();
    const std::size_t frame_bytes = native.total() * native.elemSize();

    {
        std::lock_guard<std::mutex> lock(queue_mutex_);
        if (!workers_started_ || stopping_) {
            return false;
        }
        if (in_flight_bytes_ + frame_bytes > config_.max_buffer_bytes) {
            dropped_frames_.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        in_flight_bytes_ += frame_bytes;
        queue_.push_back(EncodeTask{entity_id, log_time_ns, frame, frame_bytes});
    }
    queue_cv_.notify_one();
    return true;
}

bool McapRos2Writer::write_preencoded_png(
        std::int32_t entity_id,
        std::uint64_t log_time_ns,
        std::uint32_t width,
        std::uint32_t height,
        const std::vector<std::uint8_t>& png_bytes
)
{
    if (!opened_ || sealed_ || entity_id < 0 || png_bytes.empty()) {
        return false;
    }

    ReadyFrame ready;
    ready.entity_id = entity_id;
    ready.log_time_ns = log_time_ns;
    ready.width = width;
    ready.height = height;
    ready.png_length = static_cast<std::uint32_t>(png_bytes.size());

    const std::int32_t stamp_sec = static_cast<std::int32_t>(log_time_ns / 1000000000ULL);
    const std::uint32_t stamp_nanosec = static_cast<std::uint32_t>(log_time_ns % 1000000000ULL);
    Ros2CdrEncoder::encode_compressed_image(
            stamp_sec,
            stamp_nanosec,
            config_.frame_id,
            "png",
            png_bytes,
            ready.cdr_bytes,
            ready.png_offset_in_cdr
    );

    submit_ready_frame(std::move(ready));
    return write_errors_.load(std::memory_order_relaxed) == 0;
}

void McapRos2Writer::drain()
{
    std::vector<std::thread> to_join;
    {
        std::unique_lock<std::mutex> lock(queue_mutex_);
        if (workers_started_) {
            stopping_ = true;
            queue_cv_.notify_all();
            drain_cv_.wait(
                    lock,
                    [this]() {
                        return queue_.empty() && active_workers_ == 0;
                    }
            );
            workers_started_ = false;
            to_join.swap(workers_);
        }
    }
    for (auto& t : to_join) {
        if (t.joinable()) {
            t.join();
        }
    }

    std::lock_guard<std::mutex> lock(mcap_mutex_);
    if (!opened_ || sealed_) {
        return;
    }
    // Commit any out-of-order leftovers in deterministic entity_id order if gaps occurred.
    for (auto& [eid, ready] : reorder_buffer_) {
        commit_ready_frame_locked(ready);
        if (eid >= next_commit_entity_id_) {
            next_commit_entity_id_ = eid + 1;
        }
    }
    reorder_buffer_.clear();
    flush_last_chunk_locked();
}

void McapRos2Writer::seal(
        const baas::recording::v1::SampleMetadata& sample_meta,
        baas::recording::v1::TimelineIndex& timeline_index
)
{
    drain();

    std::lock_guard<std::mutex> lock(mcap_mutex_);
    if (!opened_ || sealed_) {
        return;
    }

    flush_last_chunk_locked();

    // Populate entity-level O(1) mmap lookup arrays in TimelineIndex.
    timeline_index.set_entity_count(static_cast<std::uint64_t>(entity_locations_.size()));
    timeline_index.clear_entity_mcap_png_offset();
    timeline_index.clear_entity_mcap_png_length();
    timeline_index.clear_entity_log_time_ns();
    timeline_index.clear_entity_width();
    timeline_index.clear_entity_height();

    for (const auto& loc : entity_locations_) {
        timeline_index.add_entity_mcap_png_offset(loc.ok ? loc.png_offset : 0u);
        timeline_index.add_entity_mcap_png_length(loc.ok ? loc.png_length : 0u);
        timeline_index.add_entity_log_time_ns(loc.log_time_ns);
        timeline_index.add_entity_width(loc.width);
        timeline_index.add_entity_height(loc.height);
    }

    std::string meta_bytes;
    if (!sample_meta.SerializeToString(&meta_bytes)) {
        throw std::runtime_error("McapRos2Writer: failed to serialize SampleMetadata protobuf.");
    }

    std::string timeline_bytes;
    if (!timeline_index.SerializeToString(&timeline_bytes)) {
        throw std::runtime_error("McapRos2Writer: failed to serialize TimelineIndex protobuf.");
    }

    const mcap::Timestamp att_time = sample_meta.start_epoch_ns() > 0
            ? static_cast<mcap::Timestamp>(sample_meta.start_epoch_ns())
            : 0u;

    mcap::Attachment meta_att;
    meta_att.logTime = att_time;
    meta_att.createTime = att_time;
    meta_att.name = McapDatasetTools::kAttachmentSampleMeta;
    meta_att.mediaType = "application/x-protobuf";
    meta_att.data = reinterpret_cast<const std::byte*>(meta_bytes.data());
    meta_att.dataSize = meta_bytes.size();
    const mcap::Status st_meta = impl_->writer.write(meta_att);
    if (!st_meta.ok()) {
        throw std::runtime_error("McapRos2Writer: failed to write sample_meta attachment: " + st_meta.message);
    }

    mcap::Attachment timeline_att;
    timeline_att.logTime = att_time;
    timeline_att.createTime = att_time;
    timeline_att.name = McapDatasetTools::kAttachmentTimelineIndex;
    timeline_att.mediaType = "application/x-protobuf";
    timeline_att.data = reinterpret_cast<const std::byte*>(timeline_bytes.data());
    timeline_att.dataSize = timeline_bytes.size();
    const mcap::Status st_tl = impl_->writer.write(timeline_att);
    if (!st_tl.ok()) {
        throw std::runtime_error("McapRos2Writer: failed to write timeline_index attachment: " + st_tl.message);
    }

    const std::uint64_t msg_count = impl_->writer.statistics().messageCount;
    const std::uint64_t msg_start = impl_->writer.statistics().messageStartTime;
    const std::uint64_t msg_end = impl_->writer.statistics().messageEndTime;
    const std::int64_t start_ns = msg_count > 0
            ? static_cast<std::int64_t>(msg_start)
            : sample_meta.start_epoch_ns();
    const std::int64_t duration_ns = (msg_count > 0 && msg_end >= msg_start)
            ? static_cast<std::int64_t>(msg_end - msg_start)
            : sample_meta.duration_ns();

    impl_->writer.close();
    sealed_ = true;
    opened_ = false;

    if (!config_.metadata_yaml_path.empty()) {
        McapDatasetTools::write_ros2_metadata_yaml_atomic(
                config_.metadata_yaml_path,
                sample_meta,
                config_.mcap_path.filename().string(),
                msg_count,
                start_ns,
                duration_ns
        );
    }
}

void McapRos2Writer::abort()
{
    drain();
    std::lock_guard<std::mutex> lock(mcap_mutex_);
    if (opened_ && !sealed_) {
        impl_->writer.terminate();
        impl_->sink.end();
        opened_ = false;
    }
}

McapRos2WriterStats McapRos2Writer::stats() const
{
    McapRos2WriterStats out;
    out.written_frames = written_frames_.load(std::memory_order_relaxed);
    out.dropped_frames = dropped_frames_.load(std::memory_order_relaxed);
    out.write_errors = write_errors_.load(std::memory_order_relaxed);
    out.bytes_written = bytes_written_.load(std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> lock(queue_mutex_);
        out.queued_frames = queue_.size();
        out.in_flight_bytes = in_flight_bytes_;
        out.last_error = last_error_;
    }
    return out;
}

const std::vector<EntityMcapLocation>& McapRos2Writer::entity_locations() const noexcept
{
    return entity_locations_;
}

void McapRos2Writer::worker_loop()
{
    const std::vector<int> encode_params = {
        cv::IMWRITE_PNG_COMPRESSION,
        config_.png_compression
    };
    std::vector<std::uint8_t> png_buffer;
    png_buffer.reserve(2ULL * 1024ULL * 1024ULL);

    while (true) {
        EncodeTask task;
        {
            std::unique_lock<std::mutex> lock(queue_mutex_);
            queue_cv_.wait(
                    lock,
                    [this]() {
                        return !queue_.empty() || stopping_;
                    }
            );
            if (queue_.empty()) {
                if (stopping_) {
                    drain_cv_.notify_all();
                    return;
                }
                continue;
            }
            task = std::move(queue_.front());
            queue_.pop_front();
            ++active_workers_;
        }

        ReadyFrame ready;
        ready.entity_id = task.entity_id;
        ready.log_time_ns = task.log_time_ns;

        try {
            const cv::Mat& native = task.frame.native();
            ready.width = static_cast<std::uint32_t>(native.cols);
            ready.height = static_cast<std::uint32_t>(native.rows);
            png_buffer.clear();
            const bool ok = cv::imencode(".png", native, png_buffer, encode_params);
            if (!ok || png_buffer.empty()) {
                ready.failed = true;
                ready.error_message = "cv::imencode failed for entity " + std::to_string(task.entity_id);
            } else {
                ready.png_length = static_cast<std::uint32_t>(png_buffer.size());
                const std::int32_t stamp_sec = static_cast<std::int32_t>(task.log_time_ns / 1000000000ULL);
                const std::uint32_t stamp_nanosec = static_cast<std::uint32_t>(task.log_time_ns % 1000000000ULL);
                Ros2CdrEncoder::encode_compressed_image(
                        stamp_sec,
                        stamp_nanosec,
                        config_.frame_id,
                        "png",
                        png_buffer,
                        ready.cdr_bytes,
                        ready.png_offset_in_cdr
                );
            }
        } catch (const std::exception& ex) {
            ready.failed = true;
            ready.error_message = ex.what();
        } catch (...) {
            ready.failed = true;
            ready.error_message = "Unknown exception while encoding PNG for MCAP.";
        }

        // Release ScreenshotFrame immediately back to FramePool before waiting on mcap_mutex_.
        const std::size_t released_bytes = task.byte_size;
        task.frame = ScreenshotFrame{};

        submit_ready_frame(std::move(ready));

        {
            std::lock_guard<std::mutex> lock(queue_mutex_);
            if (in_flight_bytes_ >= released_bytes) {
                in_flight_bytes_ -= released_bytes;
            } else {
                in_flight_bytes_ = 0;
            }
            --active_workers_;
            if (stopping_ && queue_.empty() && active_workers_ == 0) {
                drain_cv_.notify_all();
            }
        }
    }
}

void McapRos2Writer::submit_ready_frame(ReadyFrame ready)
{
    std::lock_guard<std::mutex> lock(mcap_mutex_);
    if (!opened_ || sealed_) {
        return;
    }

    const std::int32_t eid = ready.entity_id;
    if (eid == next_commit_entity_id_) {
        commit_ready_frame_locked(ready);
        ++next_commit_entity_id_;

        while (true) {
            auto it = reorder_buffer_.find(next_commit_entity_id_);
            if (it == reorder_buffer_.end()) {
                break;
            }
            commit_ready_frame_locked(it->second);
            reorder_buffer_.erase(it);
            ++next_commit_entity_id_;
        }
    } else if (eid > next_commit_entity_id_) {
        reorder_buffer_.emplace(eid, std::move(ready));
    } else {
        commit_ready_frame_locked(ready);
    }
}

void McapRos2Writer::commit_ready_frame_locked(ReadyFrame& ready)
{
    if (ready.entity_id >= 0 &&
        static_cast<std::size_t>(ready.entity_id) >= entity_locations_.size()) {
        entity_locations_.resize(static_cast<std::size_t>(ready.entity_id) + 1u);
    }

    if (ready.failed || ready.cdr_bytes.empty()) {
        write_errors_.fetch_add(1, std::memory_order_relaxed);
        if (!ready.error_message.empty()) {
            record_error(ready.error_message);
        }
        if (ready.entity_id >= 0) {
            entity_locations_[static_cast<std::size_t>(ready.entity_id)] = EntityMcapLocation{
                ready.entity_id, 0u, 0u, ready.log_time_ns, ready.width, ready.height, false
            };
        }
        return;
    }

    mcap::Message msg;
    msg.channelId = impl_->image_channel_id;
    msg.sequence = static_cast<std::uint32_t>(ready.entity_id);
    msg.logTime = ready.log_time_ns;
    msg.publishTime = ready.log_time_ns;
    msg.data = reinterpret_cast<const std::byte*>(ready.cdr_bytes.data());
    msg.dataSize = ready.cdr_bytes.size();

    const std::uint64_t chunks_before = impl_->writer.statistics().chunkCount;
    impl_->pending_chunk_msgs.push_back(PendingChunkMsg{
        ready.entity_id,
        static_cast<std::uint64_t>(ready.cdr_bytes.size()),
        ready.png_offset_in_cdr,
        ready.png_length,
        ready.log_time_ns,
        ready.width,
        ready.height
    });

    try {
        const mcap::Status st = impl_->writer.write(msg);
        if (!st.ok()) {
            impl_->pending_chunk_msgs.pop_back();
            write_errors_.fetch_add(1, std::memory_order_relaxed);
            record_error("McapWriter::write failed: " + st.message);
            return;
        }
        if (impl_->writer.statistics().chunkCount > chunks_before) {
            resolve_flushed_chunk_locked();
        }
        written_frames_.fetch_add(1, std::memory_order_relaxed);
        bytes_written_.fetch_add(ready.png_length, std::memory_order_relaxed);
    } catch (const std::exception& ex) {
        if (!impl_->pending_chunk_msgs.empty() &&
            impl_->pending_chunk_msgs.back().entity_id == ready.entity_id) {
            impl_->pending_chunk_msgs.pop_back();
        }
        write_errors_.fetch_add(1, std::memory_order_relaxed);
        record_error(ex.what());
    }
}

void McapRos2Writer::flush_last_chunk_locked()
{
    if (impl_->pending_chunk_msgs.empty()) {
        return;
    }
    const std::uint64_t chunks_before = impl_->writer.statistics().chunkCount;
    impl_->writer.closeLastChunk();
    if (impl_->writer.statistics().chunkCount > chunks_before) {
        resolve_flushed_chunk_locked();
    }
}

void McapRos2Writer::resolve_flushed_chunk_locked()
{
    const std::uint64_t chunk_records_offset = impl_->sink.last_chunk_records_offset();
    const std::uint64_t chunk_records_size = impl_->sink.last_chunk_records_size();

    std::uint64_t sum_msg_bytes = 0;
    for (const auto& item : impl_->pending_chunk_msgs) {
        sum_msg_bytes += kMcapMessageRecordHeaderBytes + item.cdr_size;
    }

    if (chunk_records_size < sum_msg_bytes) {
        record_error("McapRos2Writer: flushed chunk size smaller than pending message sum.");
        impl_->pending_chunk_msgs.clear();
        return;
    }

    const std::uint64_t prefix_bytes = chunk_records_size - sum_msg_bytes;
    std::uint64_t cursor = chunk_records_offset + prefix_bytes;
    for (const auto& item : impl_->pending_chunk_msgs) {
        const std::uint64_t png_file_offset = cursor + kMcapMessageRecordHeaderBytes + item.png_offset_in_cdr;
        if (item.entity_id >= 0) {
            const std::size_t idx = static_cast<std::size_t>(item.entity_id);
            if (idx >= entity_locations_.size()) {
                entity_locations_.resize(idx + 1u);
            }
            entity_locations_[idx] = EntityMcapLocation{
                item.entity_id,
                png_file_offset,
                item.png_length,
                item.log_time_ns,
                item.width,
                item.height,
                true
            };
        }
        cursor += kMcapMessageRecordHeaderBytes + item.cdr_size;
    }
    impl_->pending_chunk_msgs.clear();
}

void McapRos2Writer::record_error(const std::string& message)
{
    std::lock_guard<std::mutex> lock(queue_mutex_);
    last_error_ = message;
}

BAAS_NAMESPACE_END
