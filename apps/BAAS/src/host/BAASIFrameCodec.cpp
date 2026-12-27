#include "host/BAASIFrameCodec.h"

#include <algorithm>

#include "utils/BAASTextUtil.h"

BAAS_NAMESPACE_BEGIN

BAASNdjsonFrameCodec::BAASNdjsonFrameCodec(
        std::size_t max_frame_bytes,
        bool sanitize_on_encode
) noexcept
    : max_frame_bytes_(max_frame_bytes == 0 ? DEFAULT_MAX_FRAME_BYTES : max_frame_bytes),
      sanitize_on_encode_(sanitize_on_encode)
{
}

std::string BAASNdjsonFrameCodec::name() const
{
    return "ndjson";
}

std::size_t BAASNdjsonFrameCodec::max_frame_bytes() const noexcept
{
    return max_frame_bytes_;
}

bool BAASNdjsonFrameCodec::encode(
        std::string_view payload,
        std::string& out
) const
{
    std::string sanitized;
    std::string_view source = payload;
    if (sanitize_on_encode_ && !BAASTextUtil::validate_utf8(payload).ok) {
        sanitized = BAASTextUtil::sanitize_utf8(payload);
        source = sanitized;
    }
    if (source.size() > max_frame_bytes_) {
        return false;
    }

    out.clear();
    out.reserve(source.size() + 1U);
    if (source.find_first_of("\r\n") == std::string_view::npos) {
        out.append(source.data(), source.size());
    } else {
        for (const char ch : source) {
            out.push_back((ch == '\r' || ch == '\n') ? ' ' : ch);
        }
    }
    out.push_back('\n');
    return true;
}

BAASFrameDecodeResult BAASNdjsonFrameCodec::try_decode(std::string& buffer) const
{
    for (;;) {
        const std::size_t newline = buffer.find('\n');
        if (newline == std::string::npos) {
            if (buffer.size() > max_frame_bytes_) {
                buffer.clear();
                return BAASFrameDecodeResult{
                        BAASFrameDecodeStatus::FRAME_TOO_LARGE,
                        {},
                        "Incomplete NDJSON frame exceeded maximum allowed length"
                };
            }
            return BAASFrameDecodeResult{BAASFrameDecodeStatus::NEED_MORE_DATA, {}, {}};
        }

        std::size_t line_len = newline;
        if (line_len > 0 && buffer[line_len - 1U] == '\r') {
            --line_len;
        }
        if (line_len > max_frame_bytes_) {
            buffer.erase(0, newline + 1U);
            return BAASFrameDecodeResult{
                    BAASFrameDecodeStatus::FRAME_TOO_LARGE,
                    {},
                    "NDJSON frame exceeded maximum allowed length"
            };
        }

        std::string line(buffer.data(), line_len);
        buffer.erase(0, newline + 1U);

        if (line.empty()) {
            continue;
        }

        const BAASUtfValidationResult utf8 = BAASTextUtil::validate_utf8(line);
        if (!utf8.ok) {
            return BAASFrameDecodeResult{
                    BAASFrameDecodeStatus::INVALID_UTF8,
                    {},
                    "Invalid UTF-8 frame (" + utf8.error_code + " at byte " +
                            std::to_string(utf8.error_offset) + ")"
            };
        }

        return BAASFrameDecodeResult{BAASFrameDecodeStatus::FRAME_READY, std::move(line), {}};
    }
}

BAAS_NAMESPACE_END
