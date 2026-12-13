#include "AsyncPngWriter.h"

#include <algorithm>
#include <exception>
#include <fstream>
#include <utility>
#include <vector>

#include <opencv2/imgcodecs.hpp>

BAAS_NAMESPACE_BEGIN

AsyncPngWriter::AsyncPngWriter(AsyncPngWriterConfig config)
    : config_(config)
{
    if (config_.worker_threads == 0) {
        config_.worker_threads = 1;
    }
    if (config_.max_buffer_bytes == 0) {
        config_.max_buffer_bytes = 64ULL * 1024ULL * 1024ULL;
    }
    config_.png_compression = std::clamp(config_.png_compression, 0, 9);
}

AsyncPngWriter::~AsyncPngWriter()
{
    drain();
}

void AsyncPngWriter::start()
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (started_) {
        return;
    }
    stopping_ = false;
    started_ = true;
    workers_.reserve(config_.worker_threads);
    for (std::size_t i = 0; i < config_.worker_threads; ++i) {
        workers_.emplace_back(&AsyncPngWriter::worker_loop, this);
    }
}

bool AsyncPngWriter::try_enqueue(
        const std::filesystem::path& output_path,
        const ScreenshotFrame& frame
)
{
    if (frame.empty()) {
        return false;
    }
    const cv::Mat& native = frame.native();
    const std::size_t frame_bytes = native.total() * native.elemSize();

    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!started_ || stopping_) {
            return false;
        }
        if (in_flight_bytes_ + frame_bytes > config_.max_buffer_bytes) {
            dropped_frames_.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        in_flight_bytes_ += frame_bytes;
        queue_.push_back(WriteTask{output_path, frame, frame_bytes});
    }
    cv_.notify_one();
    return true;
}

void AsyncPngWriter::drain()
{
    std::vector<std::thread> to_join;
    {
        std::unique_lock<std::mutex> lock(mutex_);
        if (!started_) {
            return;
        }
        stopping_ = true;
        cv_.notify_all();
        drain_cv_.wait(
                lock,
                [this]() {
                    return queue_.empty() && active_workers_ == 0;
                }
        );
        started_ = false;
        to_join.swap(workers_);
    }
    for (auto& t : to_join) {
        if (t.joinable()) {
            t.join();
        }
    }
}

AsyncPngWriterStats AsyncPngWriter::stats() const
{
    AsyncPngWriterStats out;
    out.written_frames = written_frames_.load(std::memory_order_relaxed);
    out.dropped_frames = dropped_frames_.load(std::memory_order_relaxed);
    out.write_errors = write_errors_.load(std::memory_order_relaxed);
    out.bytes_written = bytes_written_.load(std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        out.queued_frames = queue_.size();
        out.in_flight_bytes = in_flight_bytes_;
        out.last_error = last_error_;
    }
    return out;
}

void AsyncPngWriter::worker_loop()
{
    const std::vector<int> encode_params = {
        cv::IMWRITE_PNG_COMPRESSION,
        config_.png_compression
    };
    std::vector<std::uint8_t> encoded_buffer;
    encoded_buffer.reserve(2ULL * 1024ULL * 1024ULL);

    while (true) {
        WriteTask task;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            cv_.wait(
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

        std::string err_msg;
        std::uint64_t file_bytes = 0;
        try {
            encoded_buffer.clear();
            const bool ok = cv::imencode(".png", task.frame.native(), encoded_buffer, encode_params);
            if (!ok || encoded_buffer.empty()) {
                err_msg = "cv::imencode failed for " + task.output_path.string();
            } else {
                std::ofstream ofs(task.output_path, std::ios::binary | std::ios::trunc);
                if (!ofs.is_open()) {
                    err_msg = "Failed to open PNG output file: " + task.output_path.string();
                } else {
                    ofs.write(
                            reinterpret_cast<const char*>(encoded_buffer.data()),
                            static_cast<std::streamsize>(encoded_buffer.size())
                    );
                    if (!ofs.good()) {
                        err_msg = "Failed to write PNG bytes: " + task.output_path.string();
                    } else {
                        file_bytes = static_cast<std::uint64_t>(encoded_buffer.size());
                    }
                }
            }
        } catch (const std::exception& ex) {
            err_msg = ex.what();
        } catch (...) {
            err_msg = "Unknown exception while encoding PNG.";
        }

        // Release ScreenshotFrame before unlocking/recycling notification so buffer returns to FramePool promptly.
        const std::size_t released_bytes = task.byte_size;
        task.frame = ScreenshotFrame{};

        if (err_msg.empty()) {
            written_frames_.fetch_add(1, std::memory_order_relaxed);
            bytes_written_.fetch_add(file_bytes, std::memory_order_relaxed);
        } else {
            write_errors_.fetch_add(1, std::memory_order_relaxed);
        }

        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!err_msg.empty()) {
                last_error_ = std::move(err_msg);
            }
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

BAAS_NAMESPACE_END
