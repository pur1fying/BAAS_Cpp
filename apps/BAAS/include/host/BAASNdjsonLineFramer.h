#ifndef BAAS_CPP_HOST_BAASNDJSONLINEFRAMER_H_
#define BAAS_CPP_HOST_BAASNDJSONLINEFRAMER_H_

#include <cstddef>
#include <cstdint>
#include <string>

#include "core_defines.h"

BAAS_NAMESPACE_BEGIN

enum class BAASFrameDecodeStatus : std::uint8_t {
    NEED_MORE_DATA = 0,
    FRAME_READY = 1,
    FRAME_TOO_LARGE = 2,
    INVALID_UTF8 = 3
};

struct BAASFrameDecodeResult {
    BAASFrameDecodeStatus status = BAASFrameDecodeStatus::NEED_MORE_DATA;
    std::string payload;
    std::string error_message;
};

// Stateful O(N) NDJSON line framer with persistent read/scan cursors and
// internal oversized-line discard state (prevents leading-newline frame smuggling).
class BAASNdjsonLineFramer {
public:
    static constexpr std::size_t DEFAULT_MAX_FRAME_BYTES = 16U * 1024U * 1024U;
    static constexpr std::size_t SHRINK_THRESHOLD_BYTES = 256U * 1024U;

    explicit BAASNdjsonLineFramer(
            std::size_t max_frame_bytes = DEFAULT_MAX_FRAME_BYTES,
            bool sanitize_on_encode = true
    ) noexcept;

    [[nodiscard]] std::size_t max_frame_bytes() const noexcept { return max_frame_bytes_; }
    [[nodiscard]] bool encode(const std::string& payload, std::string& out) const;
    void append(const char* data, std::size_t len);
    void append(const std::string& data) { append(data.data(), data.size()); }
    [[nodiscard]] BAASFrameDecodeResult try_decode();
    void reset() noexcept;
    [[nodiscard]] std::size_t buffered_bytes() const noexcept { return buffer_.size() - read_pos_; }
    [[nodiscard]] std::size_t buffer_capacity() const noexcept { return buffer_.capacity(); }

private:
    void compact_if_needed();

    std::size_t max_frame_bytes_ = DEFAULT_MAX_FRAME_BYTES;
    bool sanitize_on_encode_ = true;
    std::string buffer_;
    std::size_t read_pos_ = 0;
    std::size_t scan_pos_ = 0;
    bool discarding_until_newline_ = false;
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_HOST_BAASNDJSONLINEFRAMER_H_
