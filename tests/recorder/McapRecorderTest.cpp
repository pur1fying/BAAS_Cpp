#include <atomic>
#include <chrono>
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

#include <mcap/reader.hpp>
#include <opencv2/core.hpp>
#include <opencv2/imgcodecs.hpp>

#include "BAASLogger.h"
#include "BattleFrameRecorder.h"
#include "McapDatasetTools.h"
#include "McapRos2Writer.h"
#include "Ros2CdrEncoder.h"
#include "ScreenshotFrame.h"
#include "baas_battle_recording.pb.h"
#include "device/screenshot/BAASScreenshot.h"
#include "device/screenshot/BaseScreenshot.h"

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
                ("baas_mcap_test_" + suffix + "_" + std::to_string(stamp));
        std::filesystem::create_directories(path);
    }

    ~ScopedTempDir()
    {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

class SyntheticBackend final : public baas::BaseScreenshot {
public:
    using FrameGenerator = std::function<baas::ScreenshotFrame(
            std::uint64_t call_idx,
            baas::FramePool& native_pool,
            const std::shared_ptr<baas::FramePool>& canonical_pool,
            std::uint64_t frame_id
    )>;

    explicit SyntheticBackend(FrameGenerator gen)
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

private:
    FrameGenerator generator_;
    std::atomic<std::uint64_t> call_count_{0};
};

[[nodiscard]] baas::ScreenshotFrame make_pattern_frame(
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
    // Add deterministic per-frame pixel stripe so PNG size is realistic and verifiable.
    const int stripe_y = static_cast<int>((frame_id * 11u) % static_cast<std::uint64_t>(height));
    slot.row(stripe_y).setTo(cv::Scalar(r, b, g));
    return baas::ScreenshotFrame::from_published(
            pool.publish(std::move(slot)),
            frame_id,
            static_cast<long long>(frame_id * 33),
            canonical_pool
    );
}

[[nodiscard]] std::vector<std::uint8_t> read_file_slice(
        const std::filesystem::path& path,
        std::uint64_t offset,
        std::uint32_t length
)
{
    std::ifstream ifs(path, std::ios::binary);
    require_true(ifs.is_open(), "Failed to open file for slice read: " + path.string());
    ifs.seekg(static_cast<std::streamoff>(offset), std::ios::beg);
    std::vector<std::uint8_t> buf(length);
    ifs.read(reinterpret_cast<char*>(buf.data()), static_cast<std::streamsize>(length));
    require_true(ifs.gcount() == static_cast<std::streamsize>(length), "Short slice read");
    return buf;
}

[[nodiscard]] std::string read_text_file(const std::filesystem::path& path)
{
    std::ifstream ifs(path, std::ios::binary);
    require_true(ifs.is_open(), "Failed to open text file: " + path.string());
    return std::string((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
}

void test_ros2_cdr1_encoder_roundtrip_and_alignment()
{
    const std::vector<std::string> frame_ids = {"", "a", "ab", "abc", "abcd", "baas_emulator"};
    const std::vector<std::string> formats = {"png", "jpeg", "x", "ab"};
    const std::vector<std::uint8_t> payload = {0x89u, 0x50u, 0x4Eu, 0x47u, 0x0Du, 0x0Au, 0x1Au, 0x0Au, 0x42u};

    for (const auto& fid : frame_ids) {
        for (const auto& fmt : formats) {
            std::vector<std::uint8_t> cdr;
            std::size_t data_offset = 0;
            baas::Ros2CdrEncoder::encode_compressed_image(
                    1734990000,
                    123456789u,
                    fid,
                    fmt,
                    payload,
                    cdr,
                    data_offset
            );

            require_true(cdr.size() == data_offset + payload.size(), "CDR total size mismatch");
            require_true(cdr[0] == 0x00u && cdr[1] == 0x01u && cdr[2] == 0x00u && cdr[3] == 0x00u,
                    "CDR1-LE encapsulation header mismatch");
            require_true(((data_offset - 4u) % 4u) == 0u, "uint8[] sequence length/data boundary must be 4-byte aligned");
            require_true(std::memcmp(cdr.data() + data_offset, payload.data(), payload.size()) == 0,
                    "PNG bytes at data_offset must match verbatim");

            baas::DecodedRos2CompressedImage decoded;
            require_true(baas::Ros2CdrEncoder::decode_compressed_image(cdr, decoded), "CDR decode failed");
            require_true(decoded.stamp_sec == 1734990000, "Decoded stamp_sec mismatch");
            require_true(decoded.stamp_nanosec == 123456789u, "Decoded stamp_nanosec mismatch");
            require_true(decoded.frame_id == fid, "Decoded frame_id mismatch");
            require_true(decoded.format == fmt, "Decoded format mismatch");
            require_true(decoded.data == payload, "Decoded data payload mismatch");
        }
    }

    ++g_passed;
}

void test_mcap_session_dedup_mmap_and_ros2_reader()
{
    ScopedTempDir tmp("mcap_session");
    baas::BAASLogger null_logger(baas::LoggerMode::NULL_SINK, "test_mcap_session");

    // Emit duplicate pairs: 0, 0, 1, 1, 2, 2, ...
    auto backend = std::make_unique<SyntheticBackend>(
            [](std::uint64_t idx,
               baas::FramePool& pool,
               const std::shared_ptr<baas::FramePool>& cpool,
               std::uint64_t fid) -> baas::ScreenshotFrame {
                const std::uint8_t c = static_cast<std::uint8_t>((idx / 2) * 19 + 7);
                return make_pattern_frame(pool, cpool, idx / 2, 1280, 720, c, static_cast<std::uint8_t>(c + 3), c);
            }
    );
    baas::BAASScreenshot ss(std::move(backend), &null_logger, 0.0);

    baas::BattleRecordConfig cfg;
    cfg.dataset_root = tmp.path;
    cfg.sample_id = "yesod_mcap_30fps";
    cfg.mode = baas::RecordMode::SESSION;
    cfg.storage_format = baas::StorageFormat::MCAP;
    cfg.target_fps = 30.0;
    cfg.duration_sec = 0.45;
    cfg.dedup_exact = true;
    cfg.enforce_720p = true;
    cfg.writer_threads = 2;
    cfg.server = "CN";
    cfg.language = "zh-cn";
    cfg.boss = "Yesod_Extreme_Mock";
    cfg.formation = {"Hina (Dress)", "Mika", "Kisaki"};
    cfg.scene_tags = {"ta_mock", "mcap_test"};

    baas::BattleFrameRecorder recorder(ss, cfg);
    recorder.start();
    std::this_thread::sleep_for(std::chrono::milliseconds(90));
    recorder.mark_flag(1u);

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(4);
    while (recorder.is_running() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    recorder.stop();

    const auto summaries = recorder.finalized_samples();
    require_true(summaries.size() == 1, "Expected 1 finalized MCAP session sample");
    const auto& s = summaries[0];
    require_true(s.frame_count >= 8, "Expected >= 8 frames in MCAP session");
    require_true(s.duplicate_count >= 3, "Expected deduplication in MCAP session");
    require_true(s.unique_png_count + s.duplicate_count == s.frame_count, "unique + dup must equal frame_count");

    // Verify clean zero-JSON / zero-loose-PNG directory contract.
    const std::filesystem::path mcap_path = s.sample_dir / "yesod_mcap_30fps_0.mcap";
    const std::filesystem::path yaml_path = s.sample_dir / "metadata.yaml";
    require_true(std::filesystem::exists(mcap_path), "MCAP file missing");
    require_true(std::filesystem::exists(yaml_path), "metadata.yaml missing");
    require_true(!std::filesystem::exists(s.sample_dir / "frames"), "MCAP mode must not create frames/");
    require_true(!std::filesystem::exists(s.sample_dir / "timeline"), "MCAP mode must not create timeline/");
    require_true(!std::filesystem::exists(s.sample_dir / "sample_meta.json"), "MCAP mode must not create sample_meta.json");
    require_true(!std::filesystem::exists(s.sample_dir / "timeline.journal"), "Journal must be cleaned after seal");

    // Verify O(1) attachment read of SampleMetadata and TimelineIndex.
    baas::recording::v1::SampleMetadata sm;
    baas::recording::v1::TimelineIndex tl;
    require_true(baas::McapDatasetTools::read_mcap_attachments(mcap_path, sm, tl),
            "Failed reading Protobuf attachments from MCAP");
    require_true(sm.sample_id() == "yesod_mcap_30fps", "SampleMetadata sample_id mismatch");
    require_true(sm.server() == "CN" && sm.boss() == "Yesod_Extreme_Mock", "SampleMetadata server/boss mismatch");
    require_true(sm.formation_size() == 3 && sm.formation(0) == "Hina (Dress)", "SampleMetadata formation mismatch");
    require_true(tl.frame_count() == s.frame_count, "TimelineIndex frame_count mismatch");
    require_true(tl.entity_count() == s.unique_png_count, "TimelineIndex entity_count mismatch");
    require_true(tl.ref_frame_size() == static_cast<int>(s.frame_count), "ref_frame column length mismatch");
    require_true(tl.ref_frame(0) == 0 && tl.ref_frame(1) == 0, "Frame 1 must dedup-reference entity 0");

    bool saw_manual = false;
    for (int i = 0; i < tl.manual_flags_size(); ++i) {
        if ((tl.manual_flags(i) & 1u) != 0u) {
            saw_manual = true;
        }
    }
    require_true(saw_manual, "Expected manual flag inside TimelineIndex");

    // Cross-check EVERY message from mcap::McapReader against direct O(1) file-offset slice!
    std::ifstream ifs(mcap_path, std::ios::binary);
    mcap::McapReader reader;
    require_true(reader.open(ifs).ok(), "McapReader open failed");
    require_true(reader.readSummary(mcap::ReadSummaryMethod::NoFallbackScan).ok(), "McapReader summary failed");

    std::size_t msg_idx = 0;
    for (const auto& view : reader.readMessages()) {
        require_true(view.channel->topic == "/baas/frame/compressed", "Unexpected topic name");
        require_true(view.channel->messageEncoding == "cdr", "Unexpected message encoding");
        require_true(view.schema->name == "sensor_msgs/msg/CompressedImage", "Unexpected schema name");
        require_true(view.schema->encoding == "ros2msg", "Unexpected schema encoding");

        const auto* raw_ptr = reinterpret_cast<const std::uint8_t*>(view.message.data);
        std::vector<std::uint8_t> cdr_bytes(raw_ptr, raw_ptr + view.message.dataSize);
        baas::DecodedRos2CompressedImage decoded;
        require_true(baas::Ros2CdrEncoder::decode_compressed_image(cdr_bytes, decoded), "CDR decode failed");
        require_true(decoded.format == "png", "CompressedImage format must be png");

        const std::uint64_t off = tl.entity_mcap_png_offset(static_cast<int>(msg_idx));
        const std::uint32_t len = tl.entity_mcap_png_length(static_cast<int>(msg_idx));
        require_true(off > 0 && len == decoded.data.size(), "O(1) offset/length mismatch");

        const std::vector<std::uint8_t> direct_slice = read_file_slice(mcap_path, off, len);
        require_true(direct_slice == decoded.data, "Direct file-offset PNG bytes differ from MCAP message payload");

        // Verify PNG magic and lossless BGR decode on entity 0.
        static const std::uint8_t kPngMagic[8] = {0x89u, 0x50u, 0x4Eu, 0x47u, 0x0Du, 0x0Au, 0x1Au, 0x0Au};
        require_true(direct_slice.size() >= 8u && std::memcmp(direct_slice.data(), kPngMagic, 8u) == 0,
                "Direct slice does not start with PNG magic");
        if (msg_idx == 0) {
            const cv::Mat img = cv::imdecode(direct_slice, cv::IMREAD_COLOR);
            require_true(img.cols == 1280 && img.rows == 720, "Decoded PNG0 resolution mismatch");
            require_true(img.at<cv::Vec3b>(100, 100) == cv::Vec3b(7, 10, 7), "Decoded PNG0 pixel mismatch");
        }
        ++msg_idx;
    }
    reader.close();
    require_true(msg_idx == s.unique_png_count, "MCAP message count mismatch");

    // Verify metadata.yaml content and root dataset_index.pb.
    const std::string yaml_text = read_text_file(yaml_path);
    require_true(yaml_text.find("storage_identifier: mcap") != std::string::npos, "metadata.yaml missing mcap id");
    require_true(yaml_text.find("sensor_msgs/msg/CompressedImage") != std::string::npos, "metadata.yaml missing msg type");
    require_true(yaml_text.find("baas.sample_id: \"yesod_mcap_30fps\"") != std::string::npos, "metadata.yaml missing sample_id");

    baas::recording::v1::DatasetIndex dindex;
    require_true(baas::McapDatasetTools::read_dataset_index_pb(tmp.path, dindex), "dataset_index.pb missing");
    require_true(dindex.total_samples() == 1 && dindex.total_frames() == s.frame_count, "dataset_index.pb counts mismatch");
    require_true(dindex.samples(0).storage_format() == "mcap", "dataset_index.pb storage_format mismatch");
    ++g_passed;
}

void test_mcap_multichunk_and_still()
{
    ScopedTempDir tmp("mcap_multichunk");
    baas::BAASLogger null_logger(baas::LoggerMode::NULL_SINK, "test_mcap_multichunk");

    // Force multiple chunks by setting 512 KiB chunk size and writing high-entropy 720p frames.
    const std::filesystem::path mcap_path = tmp.path / "multi_0.mcap";
    const std::filesystem::path yaml_path = tmp.path / "metadata.yaml";

    baas::McapRos2WriterConfig wcfg;
    wcfg.mcap_path = mcap_path;
    wcfg.metadata_yaml_path = yaml_path;
    wcfg.worker_threads = 3;
    wcfg.chunk_size_bytes = 512ULL * 1024ULL;
    baas::McapRos2Writer writer(wcfg);
    writer.start();

    std::vector<cv::Mat> originals;
    const int kFrames = 6;
    for (int i = 0; i < kFrames; ++i) {
        cv::Mat img(720, 1280, CV_8UC3);
        cv::RNG rng(1000u + static_cast<unsigned>(i));
        rng.fill(img, cv::RNG::UNIFORM, 0, 256);
        originals.push_back(img);
        const baas::ScreenshotFrame sf = baas::ScreenshotFrame::from_mat(img, static_cast<std::uint64_t>(i), i * 33);
        require_true(writer.try_enqueue(i, 1735000000000000000ULL + static_cast<std::uint64_t>(i) * 33333000ULL, sf),
                "Multi-chunk enqueue failed");
    }

    baas::recording::v1::SampleMetadata sm;
    sm.set_schema_version(2u);
    sm.set_sample_id("multi");
    sm.set_width(1280u);
    sm.set_height(720u);
    sm.set_frame_count(kFrames);
    sm.set_unique_png_count(kFrames);
    sm.set_start_epoch_ns(1735000000000000000LL);

    baas::recording::v1::TimelineIndex tl;
    tl.set_schema_version(2u);
    tl.set_frame_count(kFrames);
    for (int i = 0; i < kFrames; ++i) {
        tl.add_scheduled_us(i * 33333LL);
        tl.add_capture_start_us(i * 33333LL);
        tl.add_capture_done_us(i * 33333LL + 4000LL);
        tl.add_jitter_us(0);
        tl.add_ref_frame(i);
        tl.add_manual_flags(0u);
        tl.add_dropped_before(0u);
        tl.add_record_flags(0u);
    }

    writer.seal(sm, tl);

    // Verify multiple chunks were produced and EVERY entity offset decodes bit-identically across chunks!
    std::ifstream ifs(mcap_path, std::ios::binary);
    mcap::McapReader reader;
    require_true(reader.open(ifs).ok(), "Multi-chunk open failed");
    require_true(reader.readSummary(mcap::ReadSummaryMethod::NoFallbackScan).ok(), "Multi-chunk summary failed");
    require_true(reader.chunkIndexes().size() >= 3u, "Expected >= 3 uncompressed chunks for high-entropy 720p frames");
    reader.close();

    baas::recording::v1::SampleMetadata sm_read;
    baas::recording::v1::TimelineIndex tl_read;
    require_true(baas::McapDatasetTools::read_mcap_attachments(mcap_path, sm_read, tl_read), "Multi-chunk att read failed");
    require_true(tl_read.entity_count() == static_cast<std::uint64_t>(kFrames), "Multi-chunk entity count mismatch");

    for (int i = 0; i < kFrames; ++i) {
        const auto png_bytes = read_file_slice(
                mcap_path,
                tl_read.entity_mcap_png_offset(i),
                tl_read.entity_mcap_png_length(i)
        );
        const cv::Mat decoded = cv::imdecode(png_bytes, cv::IMREAD_COLOR);
        require_true(decoded.rows == 720 && decoded.cols == 1280, "Multi-chunk decoded size mismatch");
        require_true(std::memcmp(decoded.data, originals[static_cast<std::size_t>(i)].data,
                decoded.total() * decoded.elemSize()) == 0,
                "Multi-chunk pixel mismatch at entity " + std::to_string(i));
    }

    ++g_passed;
}

void test_pack_png_sample_to_mcap_bit_exact()
{
    ScopedTempDir tmp("pack_png");
    baas::BAASLogger null_logger(baas::LoggerMode::NULL_SINK, "test_pack");

    auto backend = std::make_unique<SyntheticBackend>(
            [](std::uint64_t idx,
               baas::FramePool& pool,
               const std::shared_ptr<baas::FramePool>& cpool,
               std::uint64_t fid) -> baas::ScreenshotFrame {
                const std::uint8_t c = static_cast<std::uint8_t>(idx * 25 + 10);
                return make_pattern_frame(pool, cpool, idx, 1280, 720, c, 40, 80);
            }
    );
    baas::BAASScreenshot ss(std::move(backend), &null_logger, 0.0);

    // 1. Record a legacy PNG+NPY+JSON still sample.
    baas::BattleRecordConfig cfg;
    cfg.dataset_root = tmp.path;
    cfg.sample_id = "legacy_png_sample";
    cfg.mode = baas::RecordMode::STILL;
    cfg.storage_format = baas::StorageFormat::PNG;
    cfg.server = "JP";
    cfg.language = "ja-jp";
    cfg.boss = "Geburah";
    cfg.writer_threads = 2;

    baas::BattleFrameRecorder recorder(ss, cfg);
    recorder.start();
    require_true(recorder.capture_still(4u, 3), "capture_still failed");
    recorder.stop();

    const std::filesystem::path src_dir = tmp.path / "samples" / "legacy_png_sample";
    const std::filesystem::path dst_dir = tmp.path / "packed" / "legacy_png_sample";

    // 2. Pack bit-for-bit into MCAP + metadata.yaml.
    const baas::FinalizedSampleSummary packed =
            baas::McapDatasetTools::pack_png_sample_to_mcap(tmp.path, src_dir, dst_dir);
    require_true(packed.frame_count == 3 && packed.unique_png_count == 3, "Packed counts mismatch");

    const std::filesystem::path mcap_path = dst_dir / "legacy_png_sample_0.mcap";
    baas::recording::v1::SampleMetadata sm;
    baas::recording::v1::TimelineIndex tl;
    require_true(baas::McapDatasetTools::read_mcap_attachments(mcap_path, sm, tl), "Packed att read failed");
    require_true(sm.server() == "JP" && sm.boss() == "Geburah", "Packed metadata mismatch");

    for (int eid = 0; eid < 3; ++eid) {
        const std::filesystem::path orig_png_path = src_dir / "frames" / baas::BattleFrameRecorder::format_frame_filename(eid);
        std::ifstream ifs(orig_png_path, std::ios::binary);
        const std::vector<std::uint8_t> orig_bytes(
                (std::istreambuf_iterator<char>(ifs)),
                std::istreambuf_iterator<char>()
        );
        const std::vector<std::uint8_t> mcap_bytes = read_file_slice(
                mcap_path,
                tl.entity_mcap_png_offset(eid),
                tl.entity_mcap_png_length(eid)
        );
        require_true(mcap_bytes == orig_bytes, "Packed MCAP PNG bytes must be bit-for-bit identical to original PNG");
    }

    ++g_passed;
}

void test_battle_label_table_100k_protobuf_speed()
{
    ScopedTempDir tmp("labels_100k");
    constexpr int kFrames = 100000;
    constexpr int kSlots = 5;
    constexpr int kBoxesPerFrame = 5;
    constexpr int kTotalBoxes = kFrames * kBoxesPerFrame;

    baas::recording::v1::BattleLabelTable tbl;
    tbl.set_schema_version(2u);
    tbl.set_sample_id("bench_100k");
    tbl.set_frame_count(kFrames);
    tbl.set_max_skill_slots(kSlots);
    tbl.add_student_vocab("Hina (Dress)");
    tbl.add_student_vocab("Mika");
    tbl.add_yolo_class_names("boss");
    tbl.add_yolo_class_names("student");

    tbl.mutable_label_source()->Resize(kFrames, 1u);
    tbl.mutable_valid_mask()->Resize(kFrames, 0xFFu);
    tbl.mutable_cost_tenths()->Resize(kFrames, 65);
    tbl.mutable_battle_phase()->Resize(kFrames, 1);
    tbl.mutable_timer_tenths()->Resize(kFrames, 1800);
    tbl.mutable_boss_hp_ratio()->Resize(kFrames, 0.75f);

    tbl.mutable_skill_student_id()->Resize(kFrames * kSlots, 0);
    tbl.mutable_skill_cost()->Resize(kFrames * kSlots, 3);
    tbl.mutable_skill_state_flags()->Resize(kFrames * kSlots, 1u);

    tbl.mutable_yolo_box_offset()->Reserve(kFrames + 1);
    for (int i = 0; i <= kFrames; ++i) {
        tbl.add_yolo_box_offset(static_cast<std::uint32_t>(i * kBoxesPerFrame));
    }
    tbl.mutable_yolo_cls()->Resize(kTotalBoxes, 0u);
    tbl.mutable_yolo_cx()->Resize(kTotalBoxes, 0.5f);
    tbl.mutable_yolo_cy()->Resize(kTotalBoxes, 0.5f);
    tbl.mutable_yolo_w()->Resize(kTotalBoxes, 0.1f);
    tbl.mutable_yolo_h()->Resize(kTotalBoxes, 0.2f);
    tbl.mutable_yolo_conf()->Resize(kTotalBoxes, 1.0f);

    const std::filesystem::path labels_path = tmp.path / "labels.pb";
    const auto t0 = std::chrono::steady_clock::now();
    std::string serialized;
    require_true(tbl.SerializeToString(&serialized), "100k BattleLabelTable serialize failed");
    {
        std::ofstream ofs(labels_path, std::ios::binary | std::ios::trunc);
        ofs.write(serialized.data(), static_cast<std::streamsize>(serialized.size()));
    }
    const auto t1 = std::chrono::steady_clock::now();

    baas::recording::v1::BattleLabelTable loaded;
    {
        std::ifstream ifs(labels_path, std::ios::binary);
        require_true(loaded.ParseFromIstream(&ifs), "100k BattleLabelTable parse failed");
    }
    const auto t2 = std::chrono::steady_clock::now();

    const double write_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
    const double read_ms = std::chrono::duration<double, std::milli>(t2 - t1).count();
    const double mb = static_cast<double>(serialized.size()) / (1024.0 * 1024.0);

    std::cout << "[bench] BattleLabelTable 100k frames (500k YOLO boxes): "
              << mb << " MiB, write=" << write_ms << " ms, read=" << read_ms << " ms\n";

    require_true(loaded.frame_count() == kFrames, "Loaded frame_count mismatch");
    require_true(loaded.yolo_box_offset_size() == kFrames + 1, "Loaded CSR offsets size mismatch");
    require_true(loaded.yolo_cx_size() == kTotalBoxes, "Loaded YOLO box count mismatch");
    require_true(loaded.cost_tenths(99999) == 65, "Loaded last frame cost mismatch");
    ++g_passed;
}

} // namespace

int main()
{
    try {
        test_ros2_cdr1_encoder_roundtrip_and_alignment();
        test_mcap_session_dedup_mmap_and_ros2_reader();
        test_mcap_multichunk_and_still();
        test_pack_png_sample_to_mcap_bit_exact();
        test_battle_label_table_100k_protobuf_speed();
        std::cout << "[PASS] McapRecorderTest (" << g_passed << " test groups passed)\n";
        return 0;
    } catch (const std::exception& ex) {
        std::cerr << "[FAIL] McapRecorderTest: " << ex.what() << "\n";
        return 1;
    }
}
