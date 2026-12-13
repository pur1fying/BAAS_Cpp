#ifndef BAAS_CPP_TOOLS_BATTLE_RECORDER_TIMELINEJOURNAL_H_
#define BAAS_CPP_TOOLS_BATTLE_RECORDER_TIMELINEJOURNAL_H_

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "core_defines.h"

BAAS_NAMESPACE_BEGIN

constexpr std::uint16_t kRecordFlagExactDup = 1u << 0u;
constexpr std::uint16_t kRecordFlagWriterDropped = 1u << 1u;
constexpr std::uint16_t kRecordFlagResChanged = 1u << 2u;

struct TimelineJournalRecord {
    std::int64_t scheduled_us = 0;
    std::int64_t capture_start_us = 0;
    std::int64_t capture_done_us = 0;
    std::int32_t jitter_us = 0;
    std::int32_t ref_frame = -1;
    std::uint32_t manual_flags = 0;
    std::uint16_t dropped_before = 0;
    std::uint16_t record_flags = 0;
    std::uint32_t frame_width = 0;
    std::uint32_t frame_height = 0;
};

static_assert(sizeof(TimelineJournalRecord) == 48, "TimelineJournalRecord must stay 48 bytes.");

class TimelineJournal {
public:
    TimelineJournal() = default;

    ~TimelineJournal();

    TimelineJournal(const TimelineJournal&) = delete;
    TimelineJournal& operator=(const TimelineJournal&) = delete;

    void open(
            const std::filesystem::path& journal_path,
            std::size_t flush_every = 30
    );

    void append(const TimelineJournalRecord& record);

    void flush();

    void close();

    [[nodiscard]] bool is_open() const noexcept;

    [[nodiscard]] const std::filesystem::path& path() const noexcept;

    [[nodiscard]] static std::vector<TimelineJournalRecord> read_all(
            const std::filesystem::path& journal_path
    );

    static void compile_to_npy(
            const std::vector<TimelineJournalRecord>& records,
            const std::filesystem::path& timeline_dir
    );

    static void write_json_atomic(
            const std::filesystem::path& path,
            const nlohmann::json& payload
    );

    static void upsert_dataset_manifest_atomic(
            const std::filesystem::path& dataset_root,
            const nlohmann::json& sample_entry
    );

private:
    std::filesystem::path path_;
    std::ofstream stream_;
    std::size_t flush_every_ = 30;
    std::size_t pending_since_flush_ = 0;
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_TOOLS_BATTLE_RECORDER_TIMELINEJOURNAL_H_
