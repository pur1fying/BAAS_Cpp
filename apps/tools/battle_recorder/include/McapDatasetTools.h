#ifndef BAAS_CPP_TOOLS_BATTLE_RECORDER_MCAPDATASETTOOLS_H_
#define BAAS_CPP_TOOLS_BATTLE_RECORDER_MCAPDATASETTOOLS_H_

#include <cstdint>
#include <filesystem>
#include <string>

#include "BattleFrameRecorder.h"
#include "baas_battle_recording.pb.h"
#include "core_defines.h"

BAAS_NAMESPACE_BEGIN

class McapDatasetTools {
public:
    static constexpr const char* kAttachmentSampleMeta = "baas/sample_meta.pb";
    static constexpr const char* kAttachmentTimelineIndex = "baas/timeline_index.pb";
    static constexpr const char* kAttachmentLabels = "baas/labels.pb";
    static constexpr const char* kImageTopic = "/baas/frame/compressed";

    // Atomically writes ROS 2 rosbag2_bagfile_information (version 5) metadata.yaml.
    static void write_ros2_metadata_yaml_atomic(
            const std::filesystem::path& yaml_path,
            const baas::recording::v1::SampleMetadata& sample_meta,
            const std::string& mcap_filename,
            std::uint64_t message_count,
            std::int64_t start_time_ns,
            std::int64_t duration_ns
    );

    // Atomically upserts one sample entry into <dataset_root>/dataset_index.pb.
    static void upsert_dataset_index_pb_atomic(
            const std::filesystem::path& dataset_root,
            const baas::recording::v1::DatasetSampleEntry& sample_entry
    );

    // Reads <dataset_root>/dataset_index.pb if present; returns false if file does not exist.
    [[nodiscard]] static bool read_dataset_index_pb(
            const std::filesystem::path& dataset_root,
            baas::recording::v1::DatasetIndex& out_index
    );

    // Reads baas/sample_meta.pb and baas/timeline_index.pb attachments via MCAP AttachmentIndex (O(1) seek).
    [[nodiscard]] static bool read_mcap_attachments(
            const std::filesystem::path& mcap_path,
            baas::recording::v1::SampleMetadata& out_sample_meta,
            baas::recording::v1::TimelineIndex& out_timeline_index
    );

    // Packs an existing legacy PNG+NPY+JSON sample directory bit-for-bit losslessly into MCAP + metadata.yaml.
    [[nodiscard]] static FinalizedSampleSummary pack_png_sample_to_mcap(
            const std::filesystem::path& dataset_root,
            const std::filesystem::path& png_sample_dir,
            const std::filesystem::path& output_sample_dir
    );
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_TOOLS_BATTLE_RECORDER_MCAPDATASETTOOLS_H_
