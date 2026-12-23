#include "McapDatasetTools.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <ctime>
#include <fstream>
#include <iomanip>
#include <map>
#include <sstream>
#include <vector>

#include <mcap/reader.hpp>
#include <nlohmann/json.hpp>

#include "BAASExceptions.h"
#include "McapRos2Writer.h"
#include "TimelineJournal.h"
#include "utils/BAASNpyIO.h"

BAAS_NAMESPACE_BEGIN

namespace {

void atomic_replace_file(
        const std::filesystem::path& tmp_path,
        const std::filesystem::path& dst_path
)
{
    std::error_code ec;
    std::filesystem::rename(tmp_path, dst_path, ec);
    if (!ec) {
        return;
    }
    std::filesystem::remove(dst_path, ec);
    ec.clear();
    std::filesystem::rename(tmp_path, dst_path, ec);
    if (ec) {
        std::error_code rm_ec;
        std::filesystem::remove(tmp_path, rm_ec);
        throw PathError("McapDatasetTools: failed atomic replace for " + dst_path.string() + ": " + ec.message());
    }
}

void write_bytes_atomic(
        const std::filesystem::path& dst_path,
        const std::string& content
)
{
    if (dst_path.has_parent_path()) {
        std::filesystem::create_directories(dst_path.parent_path());
    }
    const std::filesystem::path tmp_path = dst_path.string() + ".tmp";
    {
        std::ofstream ofs(tmp_path, std::ios::binary | std::ios::trunc);
        if (!ofs.is_open()) {
            throw PathError("McapDatasetTools: failed to open temp file for writing: " + tmp_path.string());
        }
        ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
        ofs.flush();
        if (!ofs.good()) {
            throw PathError("McapDatasetTools: failed to write temp file: " + tmp_path.string());
        }
    }
    atomic_replace_file(tmp_path, dst_path);
}

[[nodiscard]] std::string yaml_quote(const std::string& raw)
{
    std::string out;
    out.reserve(raw.size() + 4u);
    out.push_back('"');
    for (const char ch : raw) {
        if (ch == '\\') {
            out += "\\\\";
        } else if (ch == '"') {
            out += "\\\"";
        } else if (ch == '\n') {
            out += "\\n";
        } else if (ch == '\r') {
            out += "\\r";
        } else if (ch == '\t') {
            out += "\\t";
        } else {
            out.push_back(ch);
        }
    }
    out.push_back('"');
    return out;
}

[[nodiscard]] std::string join_csv_repeated(const google::protobuf::RepeatedPtrField<std::string>& items)
{
    std::string out;
    for (int i = 0; i < items.size(); ++i) {
        if (i > 0) {
            out.push_back(',');
        }
        out += items.Get(i);
    }
    return out;
}

[[nodiscard]] std::string format_double(double v, int precision = 3)
{
    std::ostringstream oss;
    oss << std::fixed << std::setprecision(precision) << v;
    return oss.str();
}

[[nodiscard]] std::int64_t parse_iso8601_or_now_ns(const std::string& iso)
{
    if (iso.size() >= 19u) {
        std::tm tm_val{};
        std::istringstream iss(iso.substr(0, 19));
        iss >> std::get_time(&tm_val, "%Y-%m-%dT%H:%M:%S");
        if (!iss.fail()) {
            tm_val.tm_isdst = -1;
            const std::time_t tt = std::mktime(&tm_val);
            if (tt > 0) {
                return static_cast<std::int64_t>(tt) * 1000000000LL;
            }
        }
    }
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::system_clock::now().time_since_epoch()
    ).count();
}

[[nodiscard]] bool read_binary_file(
        const std::filesystem::path& path,
        std::vector<std::uint8_t>& out_bytes
)
{
    std::ifstream ifs(path, std::ios::binary | std::ios::ate);
    if (!ifs.is_open()) {
        return false;
    }
    const std::streamoff sz = ifs.tellg();
    if (sz <= 0) {
        return false;
    }
    out_bytes.resize(static_cast<std::size_t>(sz));
    ifs.seekg(0, std::ios::beg);
    ifs.read(reinterpret_cast<char*>(out_bytes.data()), sz);
    return ifs.good() || ifs.gcount() == sz;
}

} // namespace

void McapDatasetTools::write_ros2_metadata_yaml_atomic(
        const std::filesystem::path& yaml_path,
        const baas::recording::v1::SampleMetadata& sample_meta,
        const std::string& mcap_filename,
        std::uint64_t message_count,
        std::int64_t start_time_ns,
        std::int64_t duration_ns
)
{
    const std::int64_t safe_start = start_time_ns > 0 ? start_time_ns : 0;
    const std::int64_t safe_dur = duration_ns >= 0 ? duration_ns : 0;

    std::ostringstream oss;
    oss << "rosbag2_bagfile_information:\n"
        << "  version: 5\n"
        << "  storage_identifier: mcap\n"
        << "  duration:\n"
        << "    nanoseconds: " << safe_dur << "\n"
        << "  starting_time:\n"
        << "    nanoseconds_since_epoch: " << safe_start << "\n"
        << "  message_count: " << message_count << "\n"
        << "  topics_with_message_count:\n"
        << "    - topic_metadata:\n"
        << "        name: " << kImageTopic << "\n"
        << "        type: sensor_msgs/msg/CompressedImage\n"
        << "        serialization_format: cdr\n"
        << "        offered_qos_profiles: \"\"\n"
        << "      message_count: " << message_count << "\n"
        << "  compression_format: \"\"\n"
        << "  compression_mode: \"\"\n"
        << "  relative_file_paths:\n"
        << "    - " << yaml_quote(mcap_filename) << "\n"
        << "  files:\n"
        << "    - path: " << yaml_quote(mcap_filename) << "\n"
        << "      starting_time:\n"
        << "        nanoseconds_since_epoch: " << safe_start << "\n"
        << "      duration:\n"
        << "        nanoseconds: " << safe_dur << "\n"
        << "      message_count: " << message_count << "\n"
        << "  custom_data:\n"
        << "    baas.schema_version: " << yaml_quote(std::to_string(sample_meta.schema_version())) << "\n"
        << "    baas.sample_id: " << yaml_quote(sample_meta.sample_id()) << "\n"
        << "    baas.capture_mode: " << yaml_quote(sample_meta.capture_mode()) << "\n"
        << "    baas.server: " << yaml_quote(sample_meta.server()) << "\n"
        << "    baas.language: " << yaml_quote(sample_meta.language()) << "\n"
        << "    baas.screenshot_method: " << yaml_quote(sample_meta.screenshot_method()) << "\n"
        << "    baas.resolution: " << yaml_quote(std::to_string(sample_meta.width()) + "x" + std::to_string(sample_meta.height())) << "\n"
        << "    baas.boss: " << yaml_quote(sample_meta.boss()) << "\n"
        << "    baas.battle_type: " << yaml_quote(sample_meta.battle_type()) << "\n"
        << "    baas.slot_count: " << yaml_quote(std::to_string(sample_meta.slot_count())) << "\n"
        << "    baas.target_fps: " << yaml_quote(format_double(sample_meta.target_fps(), 2)) << "\n"
        << "    baas.actual_fps: " << yaml_quote(format_double(sample_meta.actual_fps(), 3)) << "\n"
        << "    baas.frame_count: " << yaml_quote(std::to_string(sample_meta.frame_count())) << "\n"
        << "    baas.unique_png_count: " << yaml_quote(std::to_string(sample_meta.unique_png_count())) << "\n"
        << "    baas.capture_p50_ms: " << yaml_quote(format_double(sample_meta.capture_latency_p50_ms(), 3)) << "\n"
        << "    baas.capture_p95_ms: " << yaml_quote(format_double(sample_meta.capture_latency_p95_ms(), 3)) << "\n"
        << "    baas.jitter_p95_ms: " << yaml_quote(format_double(sample_meta.jitter_p95_ms(), 3)) << "\n"
        << "    baas.formation: " << yaml_quote(join_csv_repeated(sample_meta.formation())) << "\n"
        << "    baas.scene_tags: " << yaml_quote(join_csv_repeated(sample_meta.scene_tags())) << "\n"
        << "    baas.created_at: " << yaml_quote(sample_meta.created_at()) << "\n";

    write_bytes_atomic(yaml_path, oss.str());
}

bool McapDatasetTools::read_dataset_index_pb(
        const std::filesystem::path& dataset_root,
        baas::recording::v1::DatasetIndex& out_index
)
{
    const std::filesystem::path index_path = dataset_root / "dataset_index.pb";
    if (!std::filesystem::exists(index_path)) {
        return false;
    }
    std::ifstream ifs(index_path, std::ios::binary);
    if (!ifs.is_open()) {
        return false;
    }
    return out_index.ParseFromIstream(&ifs);
}

void McapDatasetTools::upsert_dataset_index_pb_atomic(
        const std::filesystem::path& dataset_root,
        const baas::recording::v1::DatasetSampleEntry& sample_entry
)
{
    std::map<std::string, baas::recording::v1::DatasetSampleEntry> entries;

    baas::recording::v1::DatasetIndex existing;
    if (read_dataset_index_pb(dataset_root, existing)) {
        for (const auto& item : existing.samples()) {
            if (!item.sample_id().empty()) {
                entries[item.sample_id()] = item;
            }
        }
    }

    if (!sample_entry.sample_id().empty()) {
        entries[sample_entry.sample_id()] = sample_entry;
    }

    baas::recording::v1::DatasetIndex updated;
    updated.set_schema_version(2u);
    std::uint64_t total_frames = 0;
    for (const auto& [id, item] : entries) {
        *updated.add_samples() = item;
        total_frames += item.frame_count();
    }
    updated.set_total_samples(static_cast<std::uint64_t>(entries.size()));
    updated.set_total_frames(total_frames);

    std::string serialized;
    if (!updated.SerializeToString(&serialized)) {
        throw std::runtime_error("McapDatasetTools: failed to serialize DatasetIndex protobuf.");
    }
    write_bytes_atomic(dataset_root / "dataset_index.pb", serialized);
}

bool McapDatasetTools::read_mcap_attachments(
        const std::filesystem::path& mcap_path,
        baas::recording::v1::SampleMetadata& out_sample_meta,
        baas::recording::v1::TimelineIndex& out_timeline_index
)
{
    std::ifstream ifs(mcap_path, std::ios::binary);
    if (!ifs.is_open()) {
        return false;
    }

    mcap::McapReader reader;
    const mcap::Status open_st = reader.open(ifs);
    if (!open_st.ok()) {
        return false;
    }

    const mcap::Status sum_st = reader.readSummary(mcap::ReadSummaryMethod::NoFallbackScan);
    if (!sum_st.ok()) {
        reader.close();
        return false;
    }

    auto read_one = [&](const char* name, google::protobuf::Message& msg) -> bool {
        const auto& att_indexes = reader.attachmentIndexes();
        const auto it = att_indexes.find(name);
        if (it == att_indexes.end()) {
            return false;
        }
        mcap::Record rec;
        const mcap::Status rst = mcap::McapReader::ReadRecord(*reader.dataSource(), it->second.offset, &rec);
        if (!rst.ok()) {
            return false;
        }
        mcap::Attachment att;
        const mcap::Status pst = mcap::McapReader::ParseAttachment(rec, &att);
        if (!pst.ok()) {
            return false;
        }
        return msg.ParseFromArray(att.data, static_cast<int>(att.dataSize));
    };

    const bool ok_meta = read_one(kAttachmentSampleMeta, out_sample_meta);
    const bool ok_tl = read_one(kAttachmentTimelineIndex, out_timeline_index);
    reader.close();
    return ok_meta && ok_tl;
}

FinalizedSampleSummary McapDatasetTools::pack_png_sample_to_mcap(
        const std::filesystem::path& dataset_root,
        const std::filesystem::path& png_sample_dir,
        const std::filesystem::path& output_sample_dir
)
{
    const std::filesystem::path meta_json_path = png_sample_dir / "sample_meta.json";
    const std::filesystem::path timeline_dir = png_sample_dir / "timeline";
    const std::filesystem::path frames_dir = png_sample_dir / "frames";

    if (!std::filesystem::exists(meta_json_path) || !std::filesystem::exists(timeline_dir)) {
        throw PathError("McapDatasetTools::pack_png_sample_to_mcap: missing sample_meta.json or timeline/ in " +
                png_sample_dir.string());
    }

    std::ifstream mfs(meta_json_path, std::ios::binary);
    if (!mfs.is_open()) {
        throw PathError("McapDatasetTools::pack_png_sample_to_mcap: cannot open " + meta_json_path.string());
    }
    const nlohmann::json meta_json = nlohmann::json::parse(mfs);

    std::vector<std::size_t> shape;
    const auto scheduled_us = BAASNpyIO::read_typed<std::int64_t>(timeline_dir / "scheduled_us.npy", shape);
    const auto capture_start_us = BAASNpyIO::read_typed<std::int64_t>(timeline_dir / "capture_start_us.npy", shape);
    const auto capture_done_us = BAASNpyIO::read_typed<std::int64_t>(timeline_dir / "capture_done_us.npy", shape);
    const auto jitter_us = BAASNpyIO::read_typed<std::int32_t>(timeline_dir / "jitter_us.npy", shape);
    const auto ref_frame = BAASNpyIO::read_typed<std::int32_t>(timeline_dir / "ref_frame.npy", shape);
    const auto manual_flags = BAASNpyIO::read_typed<std::uint32_t>(timeline_dir / "manual_flags.npy", shape);
    const auto dropped_before = BAASNpyIO::read_typed<std::uint16_t>(timeline_dir / "dropped_before.npy", shape);
    const auto record_flags = BAASNpyIO::read_typed<std::uint16_t>(timeline_dir / "record_flags.npy", shape);

    const std::size_t n = scheduled_us.size();
    if (capture_start_us.size() != n || capture_done_us.size() != n || jitter_us.size() != n ||
        ref_frame.size() != n || manual_flags.size() != n || dropped_before.size() != n ||
        record_flags.size() != n) {
        throw ValueError("McapDatasetTools::pack_png_sample_to_mcap: timeline/*.npy length mismatch.");
    }

    const std::string sample_id = meta_json.value("sample_id", png_sample_dir.filename().string());
    const std::filesystem::path target_dir = output_sample_dir.empty() ? png_sample_dir : output_sample_dir;
    std::filesystem::create_directories(target_dir);

    const std::string mcap_filename = sample_id + "_0.mcap";
    const std::filesystem::path mcap_path = target_dir / mcap_filename;
    const std::filesystem::path yaml_path = target_dir / "metadata.yaml";

    std::uint32_t width = 1280u;
    std::uint32_t height = 720u;
    if (meta_json.contains("resolution") && meta_json["resolution"].is_array() && meta_json["resolution"].size() == 2) {
        width = meta_json["resolution"][0].get<std::uint32_t>();
        height = meta_json["resolution"][1].get<std::uint32_t>();
    }

    const std::string created_at = meta_json.value("created_at", std::string(""));
    const std::int64_t start_epoch_ns = parse_iso8601_or_now_ns(created_at);
    const std::int64_t base_us = n > 0 ? capture_start_us[0] : 0;
    const std::int64_t duration_ns = n >= 2 && capture_start_us.back() >= base_us
            ? (capture_start_us.back() - base_us) * 1000LL
            : 0;

    McapRos2WriterConfig wcfg;
    wcfg.mcap_path = mcap_path;
    wcfg.metadata_yaml_path = yaml_path;
    wcfg.chunk_size_bytes = 8ULL * 1024ULL * 1024ULL;
    McapRos2Writer writer(wcfg);
    writer.open_direct();

    // Find first tick timestamp for each unique entity_id and stream raw PNG bytes without re-encoding.
    std::map<std::int32_t, std::uint64_t> entity_timestamps;
    for (std::size_t i = 0; i < n; ++i) {
        const std::int32_t eid = ref_frame[i];
        if (eid < 0) {
            continue;
        }
        if (entity_timestamps.find(eid) == entity_timestamps.end()) {
            const std::int64_t delta_us = (std::max)(std::int64_t(0), capture_start_us[i] - base_us);
            entity_timestamps.emplace(eid, static_cast<std::uint64_t>(start_epoch_ns + delta_us * 1000LL));
        }
    }

    std::vector<std::uint8_t> png_bytes;
    std::uint64_t packed_unique = 0;
    for (const auto& [eid, log_time_ns] : entity_timestamps) {
        const std::filesystem::path png_path = frames_dir / BattleFrameRecorder::format_frame_filename(eid);
        if (!read_binary_file(png_path, png_bytes)) {
            throw PathError("McapDatasetTools::pack_png_sample_to_mcap: missing or empty PNG: " + png_path.string());
        }
        if (!writer.write_preencoded_png(eid, log_time_ns, width, height, png_bytes)) {
            throw std::runtime_error("McapDatasetTools::pack_png_sample_to_mcap: failed writing PNG entity " +
                    std::to_string(eid));
        }
        ++packed_unique;
    }

    baas::recording::v1::TimelineIndex tl;
    tl.set_schema_version(2u);
    tl.set_frame_count(static_cast<std::uint64_t>(n));
    tl.mutable_scheduled_us()->Reserve(static_cast<int>(n));
    tl.mutable_capture_start_us()->Reserve(static_cast<int>(n));
    tl.mutable_capture_done_us()->Reserve(static_cast<int>(n));
    tl.mutable_jitter_us()->Reserve(static_cast<int>(n));
    tl.mutable_ref_frame()->Reserve(static_cast<int>(n));
    tl.mutable_manual_flags()->Reserve(static_cast<int>(n));
    tl.mutable_dropped_before()->Reserve(static_cast<int>(n));
    tl.mutable_record_flags()->Reserve(static_cast<int>(n));

    for (std::size_t i = 0; i < n; ++i) {
        tl.add_scheduled_us(scheduled_us[i]);
        tl.add_capture_start_us(capture_start_us[i]);
        tl.add_capture_done_us(capture_done_us[i]);
        tl.add_jitter_us(jitter_us[i]);
        tl.add_ref_frame(ref_frame[i]);
        tl.add_manual_flags(manual_flags[i]);
        tl.add_dropped_before(dropped_before[i]);
        tl.add_record_flags(record_flags[i]);
    }

    baas::recording::v1::SampleMetadata sm;
    sm.set_schema_version(2u);
    sm.set_sample_id(sample_id);
    sm.set_source(meta_json.value("source", std::string("baas_battle_collector")));
    sm.set_capture_mode(meta_json.value("capture_mode", std::string("session")));
    sm.set_server(meta_json.value("server", std::string("unknown")));
    sm.set_language(meta_json.value("language", std::string("unknown")));
    sm.set_emulator(meta_json.value("emulator", std::string("mumu")));
    sm.set_screenshot_method(meta_json.value("screenshot_method", std::string("nemu")));
    sm.set_is_lossy(meta_json.value("is_lossy", false));
    sm.set_width(width);
    sm.set_height(height);
    sm.set_target_fps(meta_json.value("target_fps", 30.0));
    sm.set_actual_fps(meta_json.value("actual_fps", 0.0));
    sm.set_frame_count(static_cast<std::uint64_t>(n));
    sm.set_unique_png_count(packed_unique);
    sm.set_duplicate_count(meta_json.value("duplicate_count", std::uint64_t(0)));
    sm.set_duplicate_rate(meta_json.value("duplicate_rate", 0.0));
    sm.set_pacing_dropped_slots(meta_json.value("pacing_dropped_slots", std::uint64_t(0)));
    sm.set_deadline_miss_rate(meta_json.value("deadline_miss_rate", 0.0));
    sm.set_writer_dropped_count(meta_json.value("writer_dropped_count", std::uint64_t(0)));
    sm.set_capture_latency_p50_ms(meta_json.value("capture_latency_p50_ms", 0.0));
    sm.set_capture_latency_p95_ms(meta_json.value("capture_latency_p95_ms", 0.0));
    sm.set_jitter_p95_ms(meta_json.value("jitter_p95_ms", 0.0));
    sm.set_dedup_exact(meta_json.value("dedup_exact", true));
    sm.set_resolution_changed(meta_json.value("resolution_changed", false));
    sm.set_recovered(meta_json.value("recovered", false));
    sm.set_battle_type(meta_json.value("battle_type", std::string("normal")));
    sm.set_slot_count(meta_json.value("slot_count", 3u));
    sm.set_max_cost(meta_json.value("max_cost", 10.0));
    sm.set_boss(meta_json.value("boss", std::string("")));
    if (meta_json.contains("graphics") && meta_json["graphics"].is_object()) {
        const auto& g = meta_json["graphics"];
        sm.set_graphics_quality(g.value("quality", std::string("unknown")));
        sm.set_graphics_bloom(g.value("bloom", false));
        sm.set_game_fps(g.value("game_fps", 60u));
    } else {
        sm.set_graphics_quality("unknown");
        sm.set_graphics_bloom(false);
        sm.set_game_fps(60u);
    }
    if (meta_json.contains("formation") && meta_json["formation"].is_array()) {
        for (const auto& s : meta_json["formation"]) {
            if (s.is_string()) {
                sm.add_formation(s.get<std::string>());
            }
        }
    }
    if (meta_json.contains("scene_tags") && meta_json["scene_tags"].is_array()) {
        for (const auto& s : meta_json["scene_tags"]) {
            if (s.is_string()) {
                sm.add_scene_tags(s.get<std::string>());
            }
        }
    }
    sm.set_created_at(created_at);
    sm.set_collector_commit(meta_json.value("collector_commit", std::string("")));
    sm.set_mcap_filename(mcap_filename);
    sm.set_start_epoch_ns(start_epoch_ns);
    sm.set_duration_ns(duration_ns);

    writer.seal(sm, tl);

    if (!dataset_root.empty()) {
        baas::recording::v1::DatasetSampleEntry entry;
        entry.set_sample_id(sample_id);
        entry.set_relative_path("samples/" + sample_id);
        entry.set_mcap_filename(mcap_filename);
        entry.set_storage_format("mcap");
        entry.set_capture_mode(sm.capture_mode());
        entry.set_server(sm.server());
        entry.set_language(sm.language());
        entry.set_screenshot_method(sm.screenshot_method());
        entry.set_width(sm.width());
        entry.set_height(sm.height());
        entry.set_target_fps(sm.target_fps());
        entry.set_frame_count(sm.frame_count());
        entry.set_unique_png_count(sm.unique_png_count());
        for (const auto& tag : sm.scene_tags()) {
            entry.add_scene_tags(tag);
        }
        entry.set_recovered(sm.recovered());
        entry.set_has_labels_pb(std::filesystem::exists(target_dir / "labels.pb"));
        upsert_dataset_index_pb_atomic(dataset_root, entry);
    }

    FinalizedSampleSummary summary;
    summary.sample_id = sample_id;
    summary.sample_dir = target_dir;
    summary.frame_count = sm.frame_count();
    summary.unique_png_count = sm.unique_png_count();
    summary.duplicate_count = sm.duplicate_count();
    summary.pacing_dropped_slots = sm.pacing_dropped_slots();
    summary.writer_dropped_count = sm.writer_dropped_count();
    summary.width = static_cast<int>(sm.width());
    summary.height = static_cast<int>(sm.height());
    summary.actual_fps = sm.actual_fps();
    summary.capture_p50_ms = sm.capture_latency_p50_ms();
    summary.capture_p95_ms = sm.capture_latency_p95_ms();
    summary.jitter_p95_ms = sm.jitter_p95_ms();
    summary.resolution_changed = sm.resolution_changed();
    summary.recovered = sm.recovered();
    return summary;
}

BAAS_NAMESPACE_END
