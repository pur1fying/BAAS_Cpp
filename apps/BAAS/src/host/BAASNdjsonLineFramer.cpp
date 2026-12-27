#include "host/BAASNdjsonLineFramer.h"

#include <cstring>
#include <utility>

#include "utils/BAASTextUtil.h"

BAAS_NAMESPACE_BEGIN

BAASNdjsonLineFramer::BAASNdjsonLineFramer(
        std::size_t max_frame_bytes,
        bool sanitize_on_encode
) noexcept
    : max_frame_bytes_(max_frame_bytes == 0 ? DEFAULT_MAX_FRAME_BYTES : max_frame_bytes),
      sanitize_on_encode_(sanitize_on_encode)
{
}

bool BAASNdjsonLineFramer::encode(const std::string& payload, std::string& out) const
{
    std::string sanitized;
    const std::string* source = &payload;
    if (sanitize_on_encode_ && !BAASTextUtil::validate_utf8(payload).ok) {
        sanitized = BAASTextUtil::sanitize_utf8(payload);
        source = &sanitized;
    }
    if (source->size() > max_frame_bytes_) {
        return false;
    }
    out.clear();
    out.reserve(source->size() + 1U);
    if (source->find_first_of("\r\n") == std::string::npos) {
        out.append(*source);
    } else {
        for (const char ch : *source) {
            out.push_back((ch == '\r' || ch == '\n') ? ' ' : ch);
        }
    }
    out.push_back('\n');
    return true;
}

void BAASNdjsonLineFramer::append(const char* data, std::size_t len)
{
    if (data == nullptr || len == 0) {
        return;
    }
    if (discarding_until_newline_) {
        const void* found = std::memchr(data, '\n', len);
        if (found == nullptr) {
            return;
        }
        const std::size_t skip = static_cast<std::size_t>(static_cast<const char*>(found) - data) + 1U;
        discarding_until_newline_ = false;
        data += skip;
        len -= skip;
        if (len == 0) {
            return;
        }
    }
    buffer_.append(data, len);
}

void BAASNdjsonLineFramer::reset() noexcept
{
    std::string{}.swap(buffer_);
    read_pos_ = 0;
    scan_pos_ = 0;
    discarding_until_newline_ = false;
}

void BAASNdjsonLineFramer::compact_if_needed()
{
    if (read_pos_ >= buffer_.size()) {
        buffer_.clear();
        read_pos_ = 0;
        scan_pos_ = 0;
        if (buffer_.capacity() > SHRINK_THRESHOLD_BYTES) {
            std::string{}.swap(buffer_);
        }
        return;
    }
    if (read_pos_ >= buffer_.size() / 2U && read_pos_ >= 4096U) {
        const std::size_t remaining = buffer_.size() - read_pos_;
        std::memmove(buffer_.data(), buffer_.data() + read_pos_, remaining);
        buffer_.resize(remaining);
        scan_pos_ = (scan_pos_ >= read_pos_) ? (scan_pos_ - read_pos_) : 0;
        read_pos_ = 0;
    }
}

BAASFrameDecodeResult BAASNdjsonLineFramer::try_decode()
{
    for (;;) {
        if (discarding_until_newline_) {
            const std::size_t nl = buffer_.find('\n', read_pos_);
            if (nl == std::string::npos) {
                buffer_.clear();
                read_pos_ = 0;
                scan_pos_ = 0;
                compact_if_needed();
                return {BAASFrameDecodeStatus::NEED_MORE_DATA, {}, {}};
            }
            discarding_until_newline_ = false;
            read_pos_ = nl + 1U;
            scan_pos_ = read_pos_;
            compact_if_needed();
        }

        const std::size_t avail = buffer_.size() - read_pos_;
        if (avail == 0) {
            compact_if_needed();
            return {BAASFrameDecodeStatus::NEED_MORE_DATA, {}, {}};
        }

        const std::size_t newline = buffer_.find('\n', scan_pos_);
        if (newline == std::string::npos) {
            scan_pos_ = buffer_.size();
            if (avail > max_frame_bytes_ + 1U ||
                (avail == max_frame_bytes_ + 1U && buffer_.back() != '\r')) {
                buffer_.clear();
                read_pos_ = 0;
                scan_pos_ = 0;
                discarding_until_newline_ = true;
                compact_if_needed();
                return {BAASFrameDecodeStatus::FRAME_TOO_LARGE, {},
                        "Incomplete NDJSON frame exceeded maximum allowed length"};
            }
            return {BAASFrameDecodeStatus::NEED_MORE_DATA, {}, {}};
        }

        const std::size_t line_start = read_pos_;
        std::size_t line_len = newline - line_start;
        if (line_len > 0 && buffer_[line_start + line_len - 1U] == '\r') {
            --line_len;
        }
        read_pos_ = newline + 1U;
        scan_pos_ = read_pos_;

        if (line_len > max_frame_bytes_) {
            compact_if_needed();
            return {BAASFrameDecodeStatus::FRAME_TOO_LARGE, {},
                    "NDJSON frame exceeded maximum allowed length"};
        }
        if (line_len == 0) {
            compact_if_needed();
            continue;
        }

        std::string line(buffer_.data() + line_start, line_len);
        compact_if_needed();
        const BAASUtfValidationResult utf8 = BAASTextUtil::validate_utf8(line);
        if (!utf8.ok) {
            return {BAASFrameDecodeStatus::INVALID_UTF8, {},
                    "Invalid UTF-8 frame (" + std::string(utf8.error_code) + " at byte " +
                            std::to_string(utf8.error_offset) + ")"};
        }
        return {BAASFrameDecodeStatus::FRAME_READY, std::move(line), {}};
    }
}

BAAS_NAMESPACE_END
