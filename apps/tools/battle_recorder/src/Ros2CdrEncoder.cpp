#include "Ros2CdrEncoder.h"

#include <cstring>

BAAS_NAMESPACE_BEGIN

namespace {

constexpr std::size_t kCdrEncapsulationHeaderSize = 4u;

void append_u32_le(std::vector<std::uint8_t>& out, std::uint32_t value)
{
    out.push_back(static_cast<std::uint8_t>(value & 0xFFu));
    out.push_back(static_cast<std::uint8_t>((value >> 8u) & 0xFFu));
    out.push_back(static_cast<std::uint8_t>((value >> 16u) & 0xFFu));
    out.push_back(static_cast<std::uint8_t>((value >> 24u) & 0xFFu));
}

void align_payload_4(std::vector<std::uint8_t>& out)
{
    const std::size_t payload_pos = out.size() - kCdrEncapsulationHeaderSize;
    const std::size_t rem = payload_pos & 3u;
    if (rem != 0u) {
        const std::size_t pad = 4u - rem;
        out.insert(out.end(), pad, static_cast<std::uint8_t>(0u));
    }
}

void append_cdr_string(std::vector<std::uint8_t>& out, const std::string& value)
{
    align_payload_4(out);
    append_u32_le(out, static_cast<std::uint32_t>(value.size() + 1u));
    out.insert(out.end(), value.begin(), value.end());
    out.push_back(static_cast<std::uint8_t>(0u));
}

[[nodiscard]] bool read_u32_le(
        const std::vector<std::uint8_t>& buf,
        std::size_t& pos,
        std::uint32_t& out_val
)
{
    if (pos + 4u > buf.size()) {
        return false;
    }
    out_val = static_cast<std::uint32_t>(buf[pos]) |
            (static_cast<std::uint32_t>(buf[pos + 1u]) << 8u) |
            (static_cast<std::uint32_t>(buf[pos + 2u]) << 16u) |
            (static_cast<std::uint32_t>(buf[pos + 3u]) << 24u);
    pos += 4u;
    return true;
}

[[nodiscard]] bool skip_align_4(const std::vector<std::uint8_t>& buf, std::size_t& pos)
{
    const std::size_t payload_pos = pos - kCdrEncapsulationHeaderSize;
    const std::size_t rem = payload_pos & 3u;
    if (rem != 0u) {
        const std::size_t pad = 4u - rem;
        if (pos + pad > buf.size()) {
            return false;
        }
        pos += pad;
    }
    return true;
}

[[nodiscard]] bool read_cdr_string(
        const std::vector<std::uint8_t>& buf,
        std::size_t& pos,
        std::string& out_str
)
{
    if (!skip_align_4(buf, pos)) {
        return false;
    }
    std::uint32_t len_with_nul = 0;
    if (!read_u32_le(buf, pos, len_with_nul)) {
        return false;
    }
    if (len_with_nul == 0u || pos + len_with_nul > buf.size()) {
        return false;
    }
    if (buf[pos + len_with_nul - 1u] != 0u) {
        return false;
    }
    out_str.assign(
            reinterpret_cast<const char*>(buf.data() + pos),
            static_cast<std::size_t>(len_with_nul - 1u)
    );
    pos += len_with_nul;
    return true;
}

} // namespace

const std::string& Ros2CdrEncoder::compressed_image_ros2msg_schema()
{
    static const std::string kSchema =
            "std_msgs/Header header\n"
            "string format\n"
            "uint8[] data\n"
            "================================================================================\n"
            "MSG: std_msgs/Header\n"
            "builtin_interfaces/Time stamp\n"
            "string frame_id\n"
            "================================================================================\n"
            "MSG: builtin_interfaces/Time\n"
            "int32 sec\n"
            "uint32 nanosec\n";
    return kSchema;
}

void Ros2CdrEncoder::encode_compressed_image(
        std::int32_t stamp_sec,
        std::uint32_t stamp_nanosec,
        const std::string& frame_id,
        const std::string& format,
        const std::vector<std::uint8_t>& image_bytes,
        std::vector<std::uint8_t>& out_cdr,
        std::size_t& out_data_offset
)
{
    out_cdr.clear();
    out_cdr.reserve(64u + frame_id.size() + format.size() + image_bytes.size());

    // OMG CDR1 Little-Endian encapsulation header: {0x00, 0x01, 0x00, 0x00}.
    out_cdr.push_back(0x00u);
    out_cdr.push_back(0x01u);
    out_cdr.push_back(0x00u);
    out_cdr.push_back(0x00u);

    append_u32_le(out_cdr, static_cast<std::uint32_t>(stamp_sec));
    append_u32_le(out_cdr, stamp_nanosec);
    append_cdr_string(out_cdr, frame_id);
    append_cdr_string(out_cdr, format);

    align_payload_4(out_cdr);
    append_u32_le(out_cdr, static_cast<std::uint32_t>(image_bytes.size()));
    out_data_offset = out_cdr.size();
    out_cdr.insert(out_cdr.end(), image_bytes.begin(), image_bytes.end());
}

bool Ros2CdrEncoder::decode_compressed_image(
        const std::vector<std::uint8_t>& cdr_bytes,
        DecodedRos2CompressedImage& out_image
)
{
    if (cdr_bytes.size() < kCdrEncapsulationHeaderSize + 12u) {
        return false;
    }
    if (cdr_bytes[0] != 0x00u || cdr_bytes[1] != 0x01u || cdr_bytes[2] != 0x00u || cdr_bytes[3] != 0x00u) {
        return false;
    }

    std::size_t pos = kCdrEncapsulationHeaderSize;
    std::uint32_t sec_raw = 0;
    std::uint32_t nsec_raw = 0;
    if (!read_u32_le(cdr_bytes, pos, sec_raw) || !read_u32_le(cdr_bytes, pos, nsec_raw)) {
        return false;
    }
    out_image.stamp_sec = static_cast<std::int32_t>(sec_raw);
    out_image.stamp_nanosec = nsec_raw;

    if (!read_cdr_string(cdr_bytes, pos, out_image.frame_id)) {
        return false;
    }
    if (!read_cdr_string(cdr_bytes, pos, out_image.format)) {
        return false;
    }
    if (!skip_align_4(cdr_bytes, pos)) {
        return false;
    }
    std::uint32_t data_len = 0;
    if (!read_u32_le(cdr_bytes, pos, data_len)) {
        return false;
    }
    if (pos + data_len > cdr_bytes.size()) {
        return false;
    }
    out_image.data.assign(
            cdr_bytes.begin() + static_cast<std::ptrdiff_t>(pos),
            cdr_bytes.begin() + static_cast<std::ptrdiff_t>(pos + data_len)
    );
    return true;
}

BAAS_NAMESPACE_END
