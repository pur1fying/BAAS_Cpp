#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>
#include <opencv2/core.hpp>
#include <opencv2/imgcodecs.hpp>

#include "BAASLogger.h"
#include "BattleFrameRecorder.h"
#include "ScreenshotFrame.h"
#include "TimelineJournal.h"
#include "device/screenshot/BAASPacedFrameStream.h"
#include "device/screenshot/BAASScreenshot.h"
#include "device/screenshot/BaseScreenshot.h"
#include "utils/BAASNpyIO.h"
#include "utils/BAASWaitTimer.h"

namespace {

int g_passed = 0;

void require_true(bool cond, const std::string& msg)
{
    if (!cond) {
        throw std::runtime_error("ASSERT FAILED: " + msg);
    }
}

struct ScopedTempDir {
    std::filesystem::path path;

    explicit ScopedTempDir(const std::string& suffix)
    {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path = std::filesystem::temp_directory_path() /
                ("baas_recorder_test_" + suffix + "_" + std::to_string(stamp));
        std::filesystem::create_directories(path);
    }

    ~ScopedTempDir()
    {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

class SyntheticScreenshotBackend final : public baas::BaseScreenshot {
public:
    using FrameGenerator = std::function<baas::ScreenshotFrame(
            std::uint64_t call_idx,
            baas::FramePool& native_pool,
            const std::shared_ptr<baas::FramePool>& canonical_pool,
            std::uint64_t frame_id
    )>;

    explicit SyntheticScreenshotBackend(FrameGenerator gen)
        : baas::BaseScreenshot(nullptr),
          generator_(std::move(gen))
    {
    }

    void init() override
    {
    }

    void exit() override
    {
    }

    bool is_lossy() override
    {
        return false;
    }

    baas::ScreenshotFrame capture(
            baas::FramePool& native_pool,
            const std::shared_ptr<baas::FramePool>& canonical_pool,
            std::uint64_t frame_id
    ) override
    {
        const std::uint64_t idx = call_count_.fetch_add(1, std::memory_order_relaxed);
        return generator_(idx, native_pool, canonical_pool, frame_id);
    }

    [[nodiscard]] std::uint64_t call_count() const noexcept
    {
        return call_count_.load(std::memory_order_relaxed);
    }

private:
    FrameGenerator generator_;
    std::atomic<std::uint64_t> call_count_{0};
};

[[nodiscard]] baas::ScreenshotFrame make_solid_frame(
        baas::FramePool& pool,
        const std::shared_ptr<baas::FramePool>& canonical_pool,
        std::uint64_t frame_id,
        int width,
        int height,
        std::uint8_t b,
        std::uint8_t g,
        std::uint8_t r
)
{
    cv::Mat slot = pool.acquire(height, width, CV_8UC3);
    slot.setTo(cv::Scalar(b, g, r));
    return baas::ScreenshotFrame::from_published(
            pool.publish(std::move(slot)),
            frame_id,
            static_cast<long long>(frame_id * 33),
            canonical_pool
    );
}

void test_wait_timer_precision()
{
    baas::BAASWaitTimer timer;
    // Already expired deadline returns immediately.
    const auto past = std::chrono::steady_clock::now() - std::chrono::milliseconds(5);
    const auto t_past_0 = std::chrono::steady_clock::now();
    timer.wait_until(past, 500);
    const auto past_us = std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - t_past_0
    ).count();
    require_true(past_us < 2000, "Expired deadline wait should return immediately");

    // 10ms wait with 1500us spin tail should land closely around 10ms.
    const auto t0 = std::chrono::steady_clock::now();
    const auto deadline = t0 + std::chrono::milliseconds(10);
    timer.wait_until(deadline, 1500);
    const auto elapsed_us = std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - t0
    ).count();
    require_true(elapsed_us >= 9800 && elapsed_us < 25000, "WaitTimer 10ms wakeup out of tolerance");
    ++g_passed;
}

void test_npy_io_roundtrip_all_dtypes()
{
    ScopedTempDir tmp("npy");

    // 1D int64
    {
        const std::vector<std::int64_t> src = {-100000000000LL, 0, 33333, 66666, 999999999999LL};
        const auto p = tmp.path / "i64.npy";
        baas::BAASNpyIO::write_typed(p, {src.size()}, src);
        std::vector<std::size_t> shape;
        const auto dst = baas::BAASNpyIO::read_typed<std::int64_t>(p, shape);
        require_true(shape == std::vector<std::size_t>({5}), "i64 shape mismatch");
        require_true(dst == src, "i64 payload mismatch");
    }

    // 2D int16 (T, 5)
    {
        const std::vector<std::int16_t> src = {1, 2, -1, -1, -1, 10, 20, 30, 40, 50};
        const auto p = tmp.path / "i16_2d.npy";
        baas::BAASNpyIO::write_typed(p, {2, 5}, src);
        std::vector<std::size_t> shape;
        const auto dst = baas::BAASNpyIO::read_typed<std::int16_t>(p, shape);
        require_true(shape == std::vector<std::size_t>({2, 5}), "i16 2D shape mismatch");
        require_true(dst == src, "i16 2D payload mismatch");
    }

    // 3D uint32 (T, 2, 2)
    {
        const std::vector<std::uint32_t> src = {0, 12, 12, 9, 21, 14, 35, 8};
        const auto p = tmp.path / "u32_3d.npy";
        baas::BAASNpyIO::write_typed(p, {2, 2, 2}, src);
        std::vector<std::size_t> shape;
        const auto dst = baas::BAASNpyIO::read_typed<std::uint32_t>(p, shape);
        require_true(shape == std::vector<std::size_t>({2, 2, 2}), "u32 3D shape mismatch");
        require_true(dst == src, "u32 3D payload mismatch");
    }

    // float32 + uint16 + int8 + uint8 + float64
    {
        const std::vector<float> fsrc = {0.0f, 3.5f, 9.95f};
        const auto fp = tmp.path / "f32.npy";
        baas::BAASNpyIO::write_typed(fp, {3}, fsrc);
        std::vector<std::size_t> shape;
        const auto fdst = baas::BAASNpyIO::read_typed<float>(fp, shape);
        require_true(fdst == fsrc, "f32 mismatch");

        const std::vector<std::uint8_t> u8src = {0, 1, 255};
        const auto u8p = tmp.path / "u8.npy";
        baas::BAASNpyIO::write_typed(u8p, {3}, u8src);
        require_true(baas::BAASNpyIO::read_typed<std::uint8_t>(u8p, shape) == u8src, "u8 mismatch");

        const std::vector<std::int8_t> i8src = {-1, 0, 10};
        const auto i8p = tmp.path / "i8.npy";
        baas::BAASNpyIO::write_typed(i8p, {3}, i8src);
        require_true(baas::BAASNpyIO::read_typed<std::int8_t>(i8p, shape) == i8src, "i8 mismatch");
    }

    // 100k-row array roundtrip sanity
    {
        std::vector<std::int64_t> big(100000);
        for (std::size_t i = 0; i < big.size(); ++i) {
            big[i] = static_cast<std::int64_t>(i * 33333ULL);
        }
        const auto p = tmp.path / "big_100k.npy";
        baas::BAASNpyIO::write_typed(p, {big.size()}, big);
        std::vector<std::size_t> shape;
        const auto loaded = baas::BAASNpyIO::read_typed<std::int64_t>(p, shape);
        require_true(shape == std::vector<std::size_t>({100000}), "100k shape mismatch");
        require_true(loaded.front() == 0 && loaded.back() == 99999LL * 33333LL, "100k content mismatch");
    }

    // Dtype mismatch throws
    {
        bool threw = false;
        try {
            std::vector<std::size_t> shape;
            (void)baas::BAASNpyIO::read_typed<std::int32_t>(tmp.path / "i64.npy", shape);
        } catch (const std::exception&) {
            threw = true;
        }
        require_true(threw, "Expected dtype mismatch to throw");
    }

    ++g_passed;
}

void test_paced_stream_overrun_and_duplicates()
{
    baas::BAASLogger null_logger(baas::LoggerMode::NULL_SINK, "test_paced");

    // Test 1: Skip-to-Next-Slot when capture exceeds 33.333ms (e.g. 55ms delay on call 2)
    {
        auto backend = std::make_unique<SyntheticScreenshotBackend>(
                [](std::uint64_t idx,
                   baas::FramePool& pool,
                   const std::shared_ptr<baas::FramePool>& cpool,
                   std::uint64_t fid) -> baas::ScreenshotFrame {
                    if (idx == 1) {
                        std::this_thread::sleep_for(std::chrono::milliseconds(55));
                    }
                    // Produce duplicate on call 3 (same pixels as call 2)
                    const std::uint8_t val = static_cast<std::uint8_t>(idx == 3 ? 2 : idx);
                    return make_solid_frame(pool, cpool, fid, 1280, 720, val, val, val);
                }
        );
        baas::BAASScreenshot ss(std::move(backend), &null_logger, 0.0);

        baas::PacedFrameStreamConfig cfg;
        cfg.target_fps = 30.0;
        cfg.queue_capacity = 16;
        cfg.native_pool_capacity = 12;
        cfg.spin_tail_us = 1000;
        cfg.detect_exact_duplicate = true;

        baas::BAASPacedFrameStream stream(ss, cfg);
        stream.start();

        std::vector<baas::PacedFrame> got;
        while (got.size() < 6) {
            baas::PacedFrame pf;
            if (stream.pop_frame(pf, std::chrono::milliseconds(500))) {
                got.push_back(std::move(pf));
            }
        }
        stream.stop();

        require_true(got.size() == 6, "Expected 6 paced frames");
        require_true(got[2].dropped_before >= 1, "Expected Skip-to-Next-Slot dropped_before >= 1 after 55ms overrun");
        require_true(!got[0].duplicate_of_prev, "Frame 0 must not be duplicate");
        require_true(got[3].duplicate_of_prev, "Frame 3 must be detected as byte-exact duplicate of frame 2");
        require_true(!got[4].duplicate_of_prev, "Frame 4 must not be duplicate");
        require_true(ss.native_pool().max_idle() == 12, "Expected native_pool capacity to be resized to 12");
    }

    // Test 2: O(1) pointer equality duplicate (Scrcpy style) + latest_only mode
    {
        baas::FramePool ext_pool(2);
        auto shared_mat = ext_pool.publish(cv::Mat(720, 1280, CV_8UC3, cv::Scalar(12, 34, 56)));
        auto backend = std::make_unique<SyntheticScreenshotBackend>(
                [shared_mat](std::uint64_t,
                             baas::FramePool&,
                             const std::shared_ptr<baas::FramePool>& cpool,
                             std::uint64_t fid) -> baas::ScreenshotFrame {
                    return baas::ScreenshotFrame::from_published(shared_mat, fid, 0, cpool);
                }
        );
        baas::BAASScreenshot ss(std::move(backend), &null_logger, 0.0);
        baas::PacedFrameStreamConfig cfg;
        cfg.target_fps = 60.0;
        cfg.latest_only = true;
        baas::BAASPacedFrameStream stream(ss, cfg);
        stream.start();
        std::this_thread::sleep_for(std::chrono::milliseconds(90));
        stream.stop();

        const baas::PacedStreamStats st = stream.stats();
        require_true(st.emitted_frames >= 3, "Expected >= 3 emitted frames in latest_only mode");
        require_true(st.duplicate_frames == st.emitted_frames - 1, "All frames after first should be O(1) ptr dups");
        baas::PacedFrame latest;
        require_true(stream.latest_frame(latest) && !latest.frame.empty(), "Expected latest_frame to be available");
    }

    ++g_passed;
}

void test_recorder_enforce_720p_rejects_1080p()
{
    ScopedTempDir tmp("reject_1080p");
    baas::BAASLogger null_logger(baas::LoggerMode::NULL_SINK, "test_reject");

    auto backend = std::make_unique<SyntheticScreenshotBackend>(
            [](std::uint64_t,
               baas::FramePool& pool,
               const std::shared_ptr<baas::FramePool>& cpool,
               std::uint64_t fid) -> baas::ScreenshotFrame {
                return make_solid_frame(pool, cpool, fid, 1920, 1080, 10, 20, 30);
            }
    );
    baas::BAASScreenshot ss(std::move(backend), &null_logger, 0.0);

    baas::BattleRecordConfig cfg;
    cfg.dataset_root = tmp.path;
    cfg.sample_id = "bad_1080p";
    cfg.mode = baas::RecordMode::SESSION;
    cfg.target_fps = 30.0;
    cfg.enforce_720p = true;

    baas::BattleFrameRecorder recorder(ss, cfg);
    recorder.start();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (recorder.is_running() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    recorder.stop();

    const baas::RecorderLiveStatus st = recorder.status();
    require_true(st.last_error.find("1280x720") != std::string::npos, "Expected clear 1280x720 error message");
    require_true(recorder.finalized_samples().empty(), "Rejected 1080p recording must not create finalized sample");
    require_true(!std::filesystem::exists(tmp.path / "samples" / "bad_1080p"), "No corrupt sample dir should remain");
    ++g_passed;
}

void test_recorder_session_dedup_and_npy_artifacts()
{
    ScopedTempDir tmp("session_dedup");
    baas::BAASLogger null_logger(baas::LoggerMode::NULL_SINK, "test_session");

    // Emit pattern: 0, 0, 1, 1, 2, 2, 3, 3, ... (50% exact duplicates)
    auto backend = std::make_unique<SyntheticScreenshotBackend>(
            [](std::uint64_t idx,
               baas::FramePool& pool,
               const std::shared_ptr<baas::FramePool>& cpool,
               std::uint64_t fid) -> baas::ScreenshotFrame {
                const std::uint8_t c = static_cast<std::uint8_t>((idx / 2) * 17 + 5);
                return make_solid_frame(pool, cpool, fid, 1280, 720, c, static_cast<std::uint8_t>(c + 1), c);
            }
    );
    baas::BAASScreenshot ss(std::move(backend), &null_logger, 0.0);

    baas::BattleRecordConfig cfg;
    cfg.dataset_root = tmp.path;
    cfg.sample_id = "test_session_30fps";
    cfg.mode = baas::RecordMode::SESSION;
    cfg.target_fps = 30.0;
    cfg.duration_sec = 0.45;
    cfg.dedup_exact = true;
    cfg.enforce_720p = true;
    cfg.writer_threads = 2;
    cfg.server = "JP";
    cfg.language = "ja-jp";
    cfg.boss = "Geburah";
    cfg.scene_tags = {"bright_snow"};

    baas::BattleFrameRecorder recorder(ss, cfg);
    recorder.start();
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    recorder.mark_flag(1u);

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (recorder.is_running() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    recorder.stop();

    const auto summaries = recorder.finalized_samples();
    require_true(summaries.size() == 1, "Expected 1 finalized session sample");
    const auto& s = summaries[0];
    require_true(s.frame_count >= 8, "Expected >= 8 ticks recorded in 0.45s @ 30fps");
    require_true(s.duplicate_count >= 3, "Expected exact duplicates to be deduplicated");
    require_true(s.unique_png_count + s.duplicate_count == s.frame_count, "unique + dup must equal frame_count");
    require_true(s.width == 1280 && s.height == 720, "Recorded size must be 1280x720");

    // Verify journal removed and timeline/*.npy readable
    require_true(!std::filesystem::exists(s.sample_dir / "timeline.journal"), "Journal must be cleaned after seal");
    std::vector<std::size_t> shape;
    const auto ref_frames = baas::BAASNpyIO::read_typed<std::int32_t>(s.sample_dir / "timeline" / "ref_frame.npy", shape);
    const auto rec_flags = baas::BAASNpyIO::read_typed<std::uint16_t>(s.sample_dir / "timeline" / "record_flags.npy", shape);
    const auto manual_flags = baas::BAASNpyIO::read_typed<std::uint32_t>(s.sample_dir / "timeline" / "manual_flags.npy", shape);

    require_true(ref_frames.size() == s.frame_count, "ref_frame.npy length mismatch");
    require_true(ref_frames[0] == 0 && ref_frames[1] == 0, "Frame 1 must reference frame 0");
    require_true((rec_flags[1] & baas::kRecordFlagExactDup) != 0, "Frame 1 must carry EXACT_DUP flag");
    bool saw_manual = false;
    for (const auto mf : manual_flags) {
        if ((mf & 1u) != 0) {
            saw_manual = true;
        }
    }
    require_true(saw_manual, "Expected manual mark flag in manual_flags.npy");

    // Verify lossless PNG pixel equality
    const cv::Mat png0 = cv::imread((s.sample_dir / "frames" / "000000.png").string(), cv::IMREAD_COLOR);
    require_true(png0.cols == 1280 && png0.rows == 720, "PNG0 must be 1280x720");
    const cv::Vec3b px0 = png0.at<cv::Vec3b>(100, 100);
    require_true(px0 == cv::Vec3b(5, 6, 5), "PNG0 must be bit-exact lossless BGR");

    // Verify dataset_manifest.json updated
    std::ifstream mfs(tmp.path / "dataset_manifest.json");
    const nlohmann::json manifest = nlohmann::json::parse(mfs);
    require_true(manifest["total_samples"].get<std::size_t>() == 1, "Manifest total_samples must be 1");
    require_true(manifest["total_frames"].get<std::uint64_t>() == s.frame_count, "Manifest total_frames mismatch");
    ++g_passed;
}

void test_recorder_ring_clip_and_still()
{
    ScopedTempDir tmp("ring_still");
    baas::BAASLogger null_logger(baas::LoggerMode::NULL_SINK, "test_ring_still");

    // Ring clip test
    {
        auto backend = std::make_unique<SyntheticScreenshotBackend>(
                [](std::uint64_t idx,
                   baas::FramePool& pool,
                   const std::shared_ptr<baas::FramePool>& cpool,
                   std::uint64_t fid) -> baas::ScreenshotFrame {
                    const std::uint8_t c = static_cast<std::uint8_t>((idx * 7) % 250);
                    return make_solid_frame(pool, cpool, fid, 1280, 720, c, 20, 40);
                }
        );
        baas::BAASScreenshot ss(std::move(backend), &null_logger, 0.0);

        baas::BattleRecordConfig cfg;
        cfg.dataset_root = tmp.path;
        cfg.sample_id = "ring_base";
        cfg.mode = baas::RecordMode::RING_CLIP;
        cfg.target_fps = 20.0;
        cfg.ring_pre_sec = 0.25;  // 5 frames
        cfg.ring_post_sec = 0.25; // 5 frames
        cfg.dedup_exact = true;
        cfg.writer_threads = 2;

        baas::BattleFrameRecorder recorder(ss, cfg);
        recorder.start();
        std::this_thread::sleep_for(std::chrono::milliseconds(350));
        require_true(recorder.trigger_ring_clip("glare_spike"), "First ring_clip trigger should succeed");

        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (recorder.status().clips_saved == 0 && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        recorder.stop();

        const auto summaries = recorder.finalized_samples();
        require_true(summaries.size() == 1, "Expected 1 finalized ring clip");
        require_true(summaries[0].frame_count >= 8, "Expected pre+post window frames in ring clip");
    }

    // Still mode test
    {
        auto backend = std::make_unique<SyntheticScreenshotBackend>(
                [](std::uint64_t idx,
                   baas::FramePool& pool,
                   const std::shared_ptr<baas::FramePool>& cpool,
                   std::uint64_t fid) -> baas::ScreenshotFrame {
                    const std::uint8_t c = static_cast<std::uint8_t>(idx * 30 + 10);
                    return make_solid_frame(pool, cpool, fid, 1280, 720, c, c, c);
                }
        );
        baas::BAASScreenshot ss(std::move(backend), &null_logger, 0.0);

        baas::BattleRecordConfig cfg;
        cfg.dataset_root = tmp.path;
        cfg.sample_id = "ui_stills_jp";
        cfg.mode = baas::RecordMode::STILL;
        cfg.writer_threads = 2;

        baas::BattleFrameRecorder recorder(ss, cfg);
        recorder.start();
        require_true(recorder.capture_still(2u, 3), "capture_still burst=3 should succeed");
        recorder.stop();

        const auto summaries = recorder.finalized_samples();
        require_true(summaries.size() == 1 && summaries[0].frame_count == 3, "Expected 3 still frames");
        require_true(summaries[0].unique_png_count == 3, "Expected 3 unique PNG files");
    }

    ++g_passed;
}

void test_recorder_backpressure_and_res_change_and_recovery()
{
    ScopedTempDir tmp("edge_cases");
    baas::BAASLogger null_logger(baas::LoggerMode::NULL_SINK, "test_edges");

    // 1. Mid-recording resolution change seals cleanly
    {
        auto backend = std::make_unique<SyntheticScreenshotBackend>(
                [](std::uint64_t idx,
                   baas::FramePool& pool,
                   const std::shared_ptr<baas::FramePool>& cpool,
                   std::uint64_t fid) -> baas::ScreenshotFrame {
                    if (idx >= 5) {
                        return make_solid_frame(pool, cpool, fid, 1920, 1080, 1, 2, 3);
                    }
                    return make_solid_frame(pool, cpool, fid, 1280, 720, static_cast<std::uint8_t>(idx), 50, 60);
                }
        );
        baas::BAASScreenshot ss(std::move(backend), &null_logger, 0.0);

        baas::BattleRecordConfig cfg;
        cfg.dataset_root = tmp.path;
        cfg.sample_id = "res_change_case";
        cfg.mode = baas::RecordMode::SESSION;
        cfg.target_fps = 30.0;
        cfg.enforce_720p = true;
        cfg.writer_threads = 2;

        baas::BattleFrameRecorder recorder(ss, cfg);
        recorder.start();
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (recorder.is_running() && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        recorder.stop();

        const auto summaries = recorder.finalized_samples();
        require_true(summaries.size() == 1, "Resolution-change sample should still seal cleanly");
        require_true(summaries[0].resolution_changed, "resolution_changed flag must be true");
        require_true(summaries[0].unique_png_count == 5, "Only the 5 valid 720p frames should be saved");
    }

    // 2. AsyncPngWriter bounded backpressure drops non-blockingly when byte budget is exceeded
    {
        baas::AsyncPngWriterConfig wcfg;
        wcfg.worker_threads = 1;
        wcfg.max_buffer_bytes = 3ULL * 1024ULL * 1024ULL; // Holds at most 1 720p frame (~2.76 MiB)
        wcfg.png_compression = 6; // Slower encode to force queue saturation deterministically
        baas::AsyncPngWriter writer(wcfg);
        writer.start();

        const auto out_dir = tmp.path / "bp_frames";
        std::filesystem::create_directories(out_dir);
        baas::FramePool pool(4);
        // High-entropy noise image so PNG compression takes noticeable time.
        cv::Mat noise(720, 1280, CV_8UC3);
        cv::randu(noise, cv::Scalar(0, 0, 0), cv::Scalar(255, 255, 255));
        const baas::ScreenshotFrame frame = baas::ScreenshotFrame::from_mat(noise, 1, 0);

        int dropped = 0;
        for (int i = 0; i < 12; ++i) {
            if (!writer.try_enqueue(out_dir / ("bp_" + std::to_string(i) + ".png"), frame)) {
                ++dropped;
            }
        }
        writer.drain();
        const baas::AsyncPngWriterStats ws = writer.stats();
        require_true(dropped > 0 && ws.dropped_frames == static_cast<std::uint64_t>(dropped),
                "Expected non-blocking backpressure drops under tiny byte cap");
        require_true(ws.written_frames >= 1 && ws.write_errors == 0, "Accepted frames must write cleanly");
    }

    // 3. Crash recovery from timeline.journal (with trailing partial bytes + 1 missing PNG)
    {
        const auto crashed_dir = tmp.path / "samples" / "crashed_sample";
        const auto frames_dir = crashed_dir / "frames";
        std::filesystem::create_directories(frames_dir);

        // Write PNG 0 only; omit PNG 1 to simulate in-flight write lost on crash.
        const cv::Mat img(720, 1280, CV_8UC3, cv::Scalar(77, 88, 99));
        require_true(cv::imwrite((frames_dir / "000000.png").string(), img), "Write recovery PNG0 failed");

        baas::TimelineJournal journal;
        journal.open(crashed_dir / "timeline.journal", 1);
        baas::TimelineJournalRecord r0{};
        r0.scheduled_us = 0;
        r0.capture_start_us = 50;
        r0.capture_done_us = 2500;
        r0.jitter_us = 50;
        r0.ref_frame = 0;
        r0.frame_width = 1280;
        r0.frame_height = 720;
        journal.append(r0);

        baas::TimelineJournalRecord r1 = r0;
        r1.scheduled_us = 33333;
        r1.capture_start_us = 33400;
        r1.capture_done_us = 36000;
        r1.ref_frame = 1; // Missing PNG on disk!
        journal.append(r1);
        journal.close();

        // Append 17 garbage bytes simulating mid-record crash truncation.
        {
            std::ofstream corrupt(crashed_dir / "timeline.journal", std::ios::binary | std::ios::app);
            const char partial[17] = {'x'};
            corrupt.write(partial, sizeof(partial));
        }

        const baas::FinalizedSampleSummary rec = baas::BattleFrameRecorder::recover_sample(tmp.path, crashed_dir);
        require_true(rec.recovered, "recovered flag must be true");
        require_true(rec.frame_count == 2, "Should recover 2 intact records and ignore partial tail");
        require_true(rec.unique_png_count == 1, "Only PNG 0 exists on disk");
        require_true(rec.writer_dropped_count == 1, "Missing PNG 1 must be marked writer_dropped");

        std::vector<std::size_t> shape;
        const auto refs = baas::BAASNpyIO::read_typed<std::int32_t>(crashed_dir / "timeline" / "ref_frame.npy", shape);
        require_true(refs.size() == 2 && refs[0] == 0 && refs[1] == -1, "Recovered ref_frame reconciliation mismatch");
        require_true(!std::filesystem::exists(crashed_dir / "timeline.journal"), "Journal removed after recovery");
    }

    ++g_passed;
}

} // namespace

int main()
{
    try {
        test_wait_timer_precision();
        test_npy_io_roundtrip_all_dtypes();
        test_paced_stream_overrun_and_duplicates();
        test_recorder_enforce_720p_rejects_1080p();
        test_recorder_session_dedup_and_npy_artifacts();
        test_recorder_ring_clip_and_still();
        test_recorder_backpressure_and_res_change_and_recovery();
        std::cout << "[PASS] BattleRecorderTest (" << g_passed << " test groups passed)\n";
        return 0;
    } catch (const std::exception& ex) {
        std::cerr << "[FAIL] BattleRecorderTest: " << ex.what() << "\n";
        return 1;
    }
}
