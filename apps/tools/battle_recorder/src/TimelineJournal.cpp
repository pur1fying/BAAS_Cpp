#include "TimelineJournal.h"

#include <array>
#include <cstring>
#include <map>
#include <sstream>

#include "BAASExceptions.h"
#include "utils/BAASNpyIO.h"

BAAS_NAMESPACE_BEGIN

namespace {

constexpr std::array<char, 8> kJournalMagic = {'B', 'A', 'A', 'S', 'J', 'R', 'N', '1'};

struct JournalFileHeader {
    char magic[8];
    std::uint32_t version;
    std::uint32_t record_size;
};

static_assert(sizeof(JournalFileHeader) == 16, "JournalFileHeader must stay 16 bytes.");

void atomic_replace_path(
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
        throw PathError("TimelineJournal: failed atomic replace for " + dst_path.string() + ": " + ec.message());
    }
}

} // namespace

TimelineJournal::~TimelineJournal()
{
    close();
}

void TimelineJournal::open(
        const std::filesystem::path& journal_path,
        std::size_t flush_every
)
{
    close();
    if (journal_path.has_parent_path()) {
        std::filesystem::create_directories(journal_path.parent_path());
    }

    stream_.open(journal_path, std::ios::binary | std::ios::trunc);
    if (!stream_.is_open()) {
        throw PathError("TimelineJournal: failed to open journal for writing: " + journal_path.string());
    }

    JournalFileHeader hdr{};
    std::memcpy(hdr.magic, kJournalMagic.data(), kJournalMagic.size());
    hdr.version = 1u;
    hdr.record_size = static_cast<std::uint32_t>(sizeof(TimelineJournalRecord));
    stream_.write(reinterpret_cast<const char*>(&hdr), static_cast<std::streamsize>(sizeof(hdr)));
    stream_.flush();
    if (!stream_.good()) {
        throw PathError("TimelineJournal: failed to write journal header: " + journal_path.string());
    }

    path_ = journal_path;
    flush_every_ = flush_every == 0 ? 1 : flush_every;
    pending_since_flush_ = 0;
}

void TimelineJournal::append(const TimelineJournalRecord& record)
{
    if (!stream_.is_open()) {
        return;
    }
    stream_.write(
            reinterpret_cast<const char*>(&record),
            static_cast<std::streamsize>(sizeof(TimelineJournalRecord))
    );
    ++pending_since_flush_;
    if (pending_since_flush_ >= flush_every_) {
        stream_.flush();
        pending_since_flush_ = 0;
    }
}

void TimelineJournal::flush()
{
    if (stream_.is_open()) {
        stream_.flush();
        pending_since_flush_ = 0;
    }
}

void TimelineJournal::close()
{
    if (stream_.is_open()) {
        stream_.flush();
        stream_.close();
        pending_since_flush_ = 0;
    }
}

bool TimelineJournal::is_open() const noexcept
{
    return stream_.is_open();
}

const std::filesystem::path& TimelineJournal::path() const noexcept
{
    return path_;
}

std::vector<TimelineJournalRecord> TimelineJournal::read_all(
        const std::filesystem::path& journal_path
)
{
    std::ifstream ifs(journal_path, std::ios::binary);
    if (!ifs.is_open()) {
        throw PathError("TimelineJournal: failed to open journal for reading: " + journal_path.string());
    }

    JournalFileHeader hdr{};
    ifs.read(reinterpret_cast<char*>(&hdr), static_cast<std::streamsize>(sizeof(hdr)));
    if (!ifs.good() ||
        std::memcmp(hdr.magic, kJournalMagic.data(), kJournalMagic.size()) != 0 ||
        hdr.version != 1u ||
        hdr.record_size != sizeof(TimelineJournalRecord)) {
        throw ValueError("TimelineJournal: invalid journal header in " + journal_path.string());
    }

    std::vector<TimelineJournalRecord> records;
    TimelineJournalRecord rec{};
    while (true) {
        ifs.read(reinterpret_cast<char*>(&rec), static_cast<std::streamsize>(sizeof(rec)));
        if (ifs.gcount() != static_cast<std::streamsize>(sizeof(rec))) {
            // Safely discard any partial trailing record left by an abrupt process crash.
            break;
        }
        records.push_back(rec);
    }
    return records;
}

void TimelineJournal::compile_to_npy(
        const std::vector<TimelineJournalRecord>& records,
        const std::filesystem::path& timeline_dir
)
{
    std::filesystem::create_directories(timeline_dir);
    const std::size_t n = records.size();
    const std::vector<std::size_t> shape = {n};

    std::vector<std::int64_t> scheduled_us(n);
    std::vector<std::int64_t> capture_start_us(n);
    std::vector<std::int64_t> capture_done_us(n);
    std::vector<std::int32_t> jitter_us(n);
    std::vector<std::int32_t> ref_frame(n);
    std::vector<std::uint32_t> manual_flags(n);
    std::vector<std::uint16_t> dropped_before(n);
    std::vector<std::uint16_t> record_flags(n);

    for (std::size_t i = 0; i < n; ++i) {
        const auto& r = records[i];
        scheduled_us[i] = r.scheduled_us;
        capture_start_us[i] = r.capture_start_us;
        capture_done_us[i] = r.capture_done_us;
        jitter_us[i] = r.jitter_us;
        ref_frame[i] = r.ref_frame;
        manual_flags[i] = r.manual_flags;
        dropped_before[i] = r.dropped_before;
        record_flags[i] = r.record_flags;
    }

    BAASNpyIO::write_typed(timeline_dir / "scheduled_us.npy", shape, scheduled_us);
    BAASNpyIO::write_typed(timeline_dir / "capture_start_us.npy", shape, capture_start_us);
    BAASNpyIO::write_typed(timeline_dir / "capture_done_us.npy", shape, capture_done_us);
    BAASNpyIO::write_typed(timeline_dir / "jitter_us.npy", shape, jitter_us);
    BAASNpyIO::write_typed(timeline_dir / "ref_frame.npy", shape, ref_frame);
    BAASNpyIO::write_typed(timeline_dir / "manual_flags.npy", shape, manual_flags);
    BAASNpyIO::write_typed(timeline_dir / "dropped_before.npy", shape, dropped_before);
    BAASNpyIO::write_typed(timeline_dir / "record_flags.npy", shape, record_flags);
}

void TimelineJournal::write_json_atomic(
        const std::filesystem::path& path,
        const nlohmann::json& payload
)
{
    if (path.has_parent_path()) {
        std::filesystem::create_directories(path.parent_path());
    }
    const std::filesystem::path tmp_path = path.string() + ".tmp";
    {
        std::ofstream ofs(tmp_path, std::ios::binary | std::ios::trunc);
        if (!ofs.is_open()) {
            throw PathError("TimelineJournal: failed to open JSON temp file: " + tmp_path.string());
        }
        const std::string dumped = payload.dump(2) + "\n";
        ofs.write(dumped.data(), static_cast<std::streamsize>(dumped.size()));
        ofs.flush();
        if (!ofs.good()) {
            throw PathError("TimelineJournal: failed to write JSON temp file: " + tmp_path.string());
        }
    }
    atomic_replace_path(tmp_path, path);
}

void TimelineJournal::upsert_dataset_manifest_atomic(
        const std::filesystem::path& dataset_root,
        const nlohmann::json& sample_entry
)
{
    const std::filesystem::path manifest_path = dataset_root / "dataset_manifest.json";
    std::map<std::string, nlohmann::json> entries;

    if (std::filesystem::exists(manifest_path)) {
        std::ifstream ifs(manifest_path, std::ios::binary);
        if (ifs.is_open()) {
            try {
                const nlohmann::json existing = nlohmann::json::parse(ifs);
                if (existing.contains("samples") && existing["samples"].is_array()) {
                    for (const auto& item : existing["samples"]) {
                        if (item.is_object() && item.contains("sample_id") && item["sample_id"].is_string()) {
                            entries[item["sample_id"].get<std::string>()] = item;
                        }
                    }
                }
            } catch (const std::exception&) {
                // Keep existing map empty if previous manifest is unreadable.
            }
        }
    }

    if (sample_entry.is_object() &&
        sample_entry.contains("sample_id") &&
        sample_entry["sample_id"].is_string()) {
        entries[sample_entry["sample_id"].get<std::string>()] = sample_entry;
    }

    nlohmann::json samples_array = nlohmann::json::array();
    nlohmann::json sample_keys = nlohmann::json::array();
    nlohmann::json frame_counts = nlohmann::json::array();
    std::uint64_t total_frames = 0;

    for (const auto& [id, entry] : entries) {
        samples_array.push_back(entry);
        sample_keys.push_back(id);
        const std::uint64_t fc = entry.value("frame_count", std::uint64_t(0));
        frame_counts.push_back(fc);
        total_frames += fc;
    }

    nlohmann::json manifest = {
        {"schema_version", 1},
        {"total_samples", entries.size()},
        {"total_frames", total_frames},
        {"sample_keys", std::move(sample_keys)},
        {"frame_counts", std::move(frame_counts)},
        {"samples", std::move(samples_array)}
    };

    write_json_atomic(manifest_path, manifest);
}

BAAS_NAMESPACE_END
