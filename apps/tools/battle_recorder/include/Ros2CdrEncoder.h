#ifndef BAAS_CPP_TOOLS_BATTLE_RECORDER_ROS2CDRENCODER_H_
#define BAAS_CPP_TOOLS_BATTLE_RECORDER_ROS2CDRENCODER_H_

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "core_defines.h"

BAAS_NAMESPACE_BEGIN

struct DecodedRos2CompressedImage {
    std::int32_t stamp_sec = 0;
    std::uint32_t stamp_nanosec = 0;
    std::string frame_id;
    std::string format;
    std::vector<std::uint8_t> data;
};

class Ros2CdrEncoder {
public:
    // Self-contained ROS 2 .msg schema definition for sensor_msgs/msg/CompressedImage.
    [[nodiscard]] static const std::string& compressed_image_ros2msg_schema();

    // Encodes sensor_msgs/msg/CompressedImage in OMG CDR1 Little-Endian format.
    // Writes the exact byte offset where image_bytes begins inside out_cdr to out_data_offset.
    static void encode_compressed_image(
            std::int32_t stamp_sec,
            std::uint32_t stamp_nanosec,
            const std::string& frame_id,
            const std::string& format,
            const std::vector<std::uint8_t>& image_bytes,
            std::vector<std::uint8_t>& out_cdr,
            std::size_t& out_data_offset
    );

    // Decodes OMG CDR1 Little-Endian sensor_msgs/msg/CompressedImage payload for verification/tools.
    [[nodiscard]] static bool decode_compressed_image(
            const std::vector<std::uint8_t>& cdr_bytes,
            DecodedRos2CompressedImage& out_image
    );
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_TOOLS_BATTLE_RECORDER_ROS2CDRENCODER_H_
