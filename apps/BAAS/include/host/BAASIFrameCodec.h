#ifndef BAAS_CPP_HOST_BAASIFRAMECODEC_H_
#define BAAS_CPP_HOST_BAASIFRAMECODEC_H_

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

#include "core_defines.h"

BAAS_NAMESPACE_BEGIN

enum class BAASFrameDecodeStatus : std::uint8_t {
    NEED_MORE_DATA = 0,
    FRAME_READY = 1,
    FRAME_TOO_LARGE = 2,
    INVALID_UTF8 = 3,
    PROTOCOL_ERROR = 4
};

struct BAASFrameDecodeResult {
    BAASFrameDecodeStatus status = BAASFrameDecodeStatus::NEED_MORE_DATA;
    std::string payload;
    std::string error_message;
};

// Minimal framing/unframing codec interface for control channel byte streams.
// Default implementation is BAASNdjsonFrameCodec; future binary codecs (e.g. BPIP) plug in here.
class BAASIFrameCodec {
public:
    virtual ~BAASIFrameCodec() = default;

    [[nodiscard]] virtual std::string name() const = 0;

    [[nodiscard]] virtual std::size_t max_frame_bytes() const noexcept = 0;

    [[nodiscard]] virtual bool encode(
            std::string_view payload,
            std::string& out
    ) const = 0;

    [[nodiscard]] virtual BAASFrameDecodeResult try_decode(std::string& buffer) const = 0;
};

class BAASNdjsonFrameCodec final : public BAASIFrameCodec {
public:
    static constexpr std::size_t DEFAULT_MAX_FRAME_BYTES = 16U * 1024U * 1024U;

    explicit BAASNdjsonFrameCodec(
            std::size_t max_frame_bytes = DEFAULT_MAX_FRAME_BYTES,
            bool sanitize_on_encode = true
    ) noexcept;

    [[nodiscard]] std::string name() const override;

    [[nodiscard]] std::size_t max_frame_bytes() const noexcept override;

    [[nodiscard]] bool encode(
            std::string_view payload,
            std::string& out
    ) const override;

    [[nodiscard]] BAASFrameDecodeResult try_decode(std::string& buffer) const override;

private:
    std::size_t max_frame_bytes_ = DEFAULT_MAX_FRAME_BYTES;
    bool sanitize_on_encode_ = true;
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_HOST_BAASIFRAMECODEC_H_
