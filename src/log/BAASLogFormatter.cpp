#include "BAASLogInternal.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>

#include "utils/BAASTextUtil.h"

BAAS_NAMESPACE_BEGIN

namespace {

std::tm to_utc_tm(std::time_t t) noexcept
{
    std::tm out{};
#ifdef _WIN32
    gmtime_s(&out, &t);
#else
    gmtime_r(&t, &out);
#endif
    return out;
}

void append_sv(
        spdlog::memory_buf_t& dest,
        std::string_view sv
)
{
    if (!sv.empty()) {
        dest.append(sv.data(), sv.data() + sv.size());
    }
}

void append_digits_fixed(
        spdlog::memory_buf_t& dest,
        int value,
        int width
)
{
    std::array<char, 16> tmp{};
    int v = value < 0 ? 0 : value;
    for (int i = width - 1; i >= 0; --i) {
        tmp[static_cast<std::size_t>(i)] = static_cast<char>('0' + (v % 10));
        v /= 10;
    }
    dest.append(tmp.data(), tmp.data() + width);
}

void append_iso8601_utc(
        spdlog::memory_buf_t& dest,
        std::chrono::system_clock::time_point tp
)
{
    const auto ms_since_epoch =
            std::chrono::duration_cast<std::chrono::milliseconds>(tp.time_since_epoch()).count();
    std::int64_t sec = ms_since_epoch / 1000;
    std::int64_t ms = ms_since_epoch % 1000;
    if (ms < 0) {
        ms += 1000;
        --sec;
    }
    const std::tm utc = to_utc_tm(static_cast<std::time_t>(sec));
    append_digits_fixed(dest, utc.tm_year + 1900, 4);
    dest.push_back('-');
    append_digits_fixed(dest, utc.tm_mon + 1, 2);
    dest.push_back('-');
    append_digits_fixed(dest, utc.tm_mday, 2);
    dest.push_back('T');
    append_digits_fixed(dest, utc.tm_hour, 2);
    dest.push_back(':');
    append_digits_fixed(dest, utc.tm_min, 2);
    dest.push_back(':');
    append_digits_fixed(dest, utc.tm_sec, 2);
    dest.push_back('.');
    append_digits_fixed(dest, static_cast<int>(ms), 3);
    dest.push_back('Z');
}

void append_i64(
        spdlog::memory_buf_t& dest,
        std::int64_t value
)
{
    std::array<char, 32> buf{};
    const auto res = std::to_chars(buf.data(), buf.data() + buf.size(), value);
    if (res.ec == std::errc{}) {
        dest.append(buf.data(), res.ptr);
    } else {
        dest.push_back('0');
    }
}

void append_u64(
        spdlog::memory_buf_t& dest,
        std::uint64_t value
)
{
    std::array<char, 32> buf{};
    const auto res = std::to_chars(buf.data(), buf.data() + buf.size(), value);
    if (res.ec == std::errc{}) {
        dest.append(buf.data(), res.ptr);
    } else {
        dest.push_back('0');
    }
}

void append_double(
        spdlog::memory_buf_t& dest,
        double value,
        bool json_mode
)
{
    if (!std::isfinite(value)) {
        append_sv(dest, json_mode ? "null" : "nan");
        return;
    }
    std::array<char, 64> buf{};
#if defined(__cpp_lib_to_chars) && __cpp_lib_to_chars >= 201611L
    const auto res = std::to_chars(buf.data(), buf.data() + buf.size(), value);
    if (res.ec == std::errc{}) {
        dest.append(buf.data(), res.ptr);
        return;
    }
#endif
    const int written = std::snprintf(buf.data(), buf.size(), "%.17g", value);
    if (written > 0) {
        dest.append(
                buf.data(),
                buf.data() + std::min<std::size_t>(static_cast<std::size_t>(written), buf.size() - 1)
        );
    } else {
        dest.push_back('0');
    }
}

std::string redact_string(
        std::string text,
        const std::vector<std::string>& secrets
)
{
    for (const std::string& secret : secrets) {
        if (secret.empty()) {
            continue;
        }
        std::size_t pos = 0;
        while ((pos = text.find(secret, pos)) != std::string::npos) {
            text.replace(pos, secret.size(), "[REDACTED]");
            pos += 10;
        }
    }
    return text;
}

void append_json_escaped(
        spdlog::memory_buf_t& dest,
        std::string_view input,
        const std::vector<std::string>& secrets
)
{
    std::string owned;
    std::string_view cleaned = input;
    if (!BAASTextUtil::validate_utf8(input).ok) {
        owned = BAASTextUtil::sanitize_utf8(input);
        cleaned = owned;
    }
    if (!secrets.empty()) {
        owned = redact_string(std::string(cleaned), secrets);
        cleaned = owned;
    }

    dest.push_back('"');
    constexpr char kHex[] = "0123456789abcdef";
    for (const char ch : cleaned) {
        const auto byte = static_cast<unsigned char>(ch);
        switch (byte) {
            case '"':
                append_sv(dest, "\\\"");
                break;
            case '\\':
                append_sv(dest, "\\\\");
                break;
            case '\b':
                append_sv(dest, "\\b");
                break;
            case '\f':
                append_sv(dest, "\\f");
                break;
            case '\n':
                append_sv(dest, "\\n");
                break;
            case '\r':
                append_sv(dest, "\\r");
                break;
            case '\t':
                append_sv(dest, "\\t");
                break;
            default:
                if (byte < 0x20u) {
                    const std::array<char, 6> esc = {
                            '\\', 'u', '0', '0', kHex[byte >> 4u], kHex[byte & 0x0Fu]
                    };
                    dest.append(esc.data(), esc.data() + esc.size());
                } else {
                    dest.push_back(ch);
                }
                break;
        }
    }
    dest.push_back('"');
}

void append_text_cleaned(
        spdlog::memory_buf_t& dest,
        std::string_view input,
        const std::vector<std::string>& secrets
)
{
    std::string owned;
    std::string_view cleaned = input;
    if (!BAASTextUtil::validate_utf8(input).ok) {
        owned = BAASTextUtil::sanitize_utf8(input);
        cleaned = owned;
    }
    if (!secrets.empty()) {
        owned = redact_string(std::string(cleaned), secrets);
        cleaned = owned;
    }
    for (const char ch : cleaned) {
        dest.push_back((ch == '\r' || ch == '\n') ? ' ' : ch);
    }
}

struct DecodedRecord {
    std::string_view target;
    std::string_view event;
    std::vector<BAASLogFieldView> fields;
};

template <typename T>
bool read_pod(
        std::string_view payload,
        std::size_t& cursor,
        T& out
) noexcept
{
    if (sizeof(T) > payload.size() - cursor) {
        return false;
    }
    std::memcpy(&out, payload.data() + cursor, sizeof(T));
    cursor += sizeof(T);
    return true;
}

bool decode_binary_record(
        std::string_view payload,
        DecodedRecord& out
)
{
    if (payload.size() < kBAASLogBinaryMagic.size() ||
        payload.substr(0, kBAASLogBinaryMagic.size()) != kBAASLogBinaryMagic) {
        return false;
    }
    std::size_t cursor = kBAASLogBinaryMagic.size();
    std::uint16_t target_len = 0;
    std::uint16_t event_len = 0;
    std::uint16_t field_count = 0;
    if (!read_pod(payload, cursor, target_len) || target_len > payload.size() - cursor) {
        return false;
    }
    out.target = payload.substr(cursor, target_len);
    cursor += target_len;

    if (!read_pod(payload, cursor, event_len) || event_len > payload.size() - cursor) {
        return false;
    }
    out.event = payload.substr(cursor, event_len);
    cursor += event_len;

    if (!read_pod(payload, cursor, field_count)) {
        return false;
    }
    out.fields.reserve(field_count);
    for (std::uint16_t i = 0; i < field_count; ++i) {
        std::uint16_t key_len = 0;
        std::uint8_t kind_raw = 0;
        if (!read_pod(payload, cursor, key_len) || key_len > payload.size() - cursor) {
            return false;
        }
        BAASLogFieldView fv;
        fv.key = payload.substr(cursor, key_len);
        cursor += key_len;

        if (!read_pod(payload, cursor, kind_raw)) {
            return false;
        }
        fv.kind = static_cast<BAASLogFieldKind>(kind_raw);
        switch (fv.kind) {
            case BAASLogFieldKind::STRING: {
                std::uint32_t str_len = 0;
                if (!read_pod(payload, cursor, str_len) ||
                    static_cast<std::size_t>(str_len) > payload.size() - cursor) {
                    return false;
                }
                fv.str_val = payload.substr(cursor, str_len);
                cursor += str_len;
                break;
            }
            case BAASLogFieldKind::INT64:
                if (!read_pod(payload, cursor, fv.i64_val)) {
                    return false;
                }
                break;
            case BAASLogFieldKind::UINT64:
                if (!read_pod(payload, cursor, fv.u64_val)) {
                    return false;
                }
                break;
            case BAASLogFieldKind::DOUBLE:
                if (!read_pod(payload, cursor, fv.dbl_val)) {
                    return false;
                }
                break;
            case BAASLogFieldKind::BOOL: {
                std::uint8_t b = 0;
                if (!read_pod(payload, cursor, b)) {
                    return false;
                }
                fv.bool_val = (b != 0);
                break;
            }
            default:
                return false;
        }
        out.fields.push_back(fv);
    }
    return true;
}

} // namespace

spdlog::level::level_enum baas_to_spdlog_level(BAASLogLevel level) noexcept
{
    switch (level) {
        case BAASLogLevel::TRACE:
            return spdlog::level::trace;
        case BAASLogLevel::DEBUG:
            return spdlog::level::debug;
        case BAASLogLevel::INFO:
            return spdlog::level::info;
        case BAASLogLevel::WARN:
            return spdlog::level::warn;
        case BAASLogLevel::ERR:
            return spdlog::level::err;
        case BAASLogLevel::CRIT:
            return spdlog::level::critical;
        case BAASLogLevel::OFF:
        default:
            return spdlog::level::off;
    }
}

BAASLogLevel baas_from_spdlog_level(spdlog::level::level_enum level) noexcept
{
    switch (level) {
        case spdlog::level::trace:
            return BAASLogLevel::TRACE;
        case spdlog::level::debug:
            return BAASLogLevel::DEBUG;
        case spdlog::level::info:
            return BAASLogLevel::INFO;
        case spdlog::level::warn:
            return BAASLogLevel::WARN;
        case spdlog::level::err:
            return BAASLogLevel::ERR;
        case spdlog::level::critical:
            return BAASLogLevel::CRIT;
        case spdlog::level::off:
        default:
            return BAASLogLevel::OFF;
    }
}

void baas_format_log_record(
        const spdlog::details::log_msg& msg,
        const BAASLogFormatContext& ctx,
        BAASLogFormat format,
        spdlog::memory_buf_t& dest
)
{
    DecodedRecord rec;
    const std::string_view raw_payload(msg.payload.data(), msg.payload.size());
    if (!decode_binary_record(raw_payload, rec)) {
        rec.target = std::string_view(msg.logger_name.data(), msg.logger_name.size());
        rec.event = raw_payload;
    }

    const std::string_view level_name = baas_log_level_name(baas_from_spdlog_level(msg.level));
    if (format == BAASLogFormat::JSONL) {
        append_sv(dest, "{\"source\":\"baas_cpp\",\"ts\":\"");
        append_iso8601_utc(dest, msg.time);
        append_sv(dest, "\",\"level\":\"");
        append_sv(dest, level_name);
        append_sv(dest, "\",\"pid\":");
        append_i64(dest, ctx.pid);
        if (!ctx.role.empty()) {
            append_sv(dest, ",\"role\":");
            append_json_escaped(dest, ctx.role, ctx.redact_secrets);
        }
        if (!ctx.config_id.empty()) {
            append_sv(dest, ",\"config_id\":");
            append_json_escaped(dest, ctx.config_id, ctx.redact_secrets);
        }
        if (!ctx.run_id.empty()) {
            append_sv(dest, ",\"run_id\":");
            append_json_escaped(dest, ctx.run_id, ctx.redact_secrets);
        }
        append_sv(dest, ",\"target\":");
        append_json_escaped(dest, rec.target, ctx.redact_secrets);
        append_sv(dest, ",\"event\":");
        append_json_escaped(dest, rec.event, ctx.redact_secrets);
        append_sv(dest, ",\"fields\":{");
        for (std::size_t i = 0; i < rec.fields.size(); ++i) {
            if (i > 0) {
                dest.push_back(',');
            }
            const BAASLogFieldView& f = rec.fields[i];
            append_json_escaped(dest, f.key, ctx.redact_secrets);
            dest.push_back(':');
            switch (f.kind) {
                case BAASLogFieldKind::STRING:
                    append_json_escaped(dest, f.str_val, ctx.redact_secrets);
                    break;
                case BAASLogFieldKind::INT64:
                    append_i64(dest, f.i64_val);
                    break;
                case BAASLogFieldKind::UINT64:
                    append_u64(dest, f.u64_val);
                    break;
                case BAASLogFieldKind::DOUBLE:
                    append_double(dest, f.dbl_val, true);
                    break;
                case BAASLogFieldKind::BOOL:
                    append_sv(dest, f.bool_val ? "true" : "false");
                    break;
            }
        }
        append_sv(dest, "}}\n");
        return;
    }

    dest.push_back('[');
    append_iso8601_utc(dest, msg.time);
    append_sv(dest, "] [");
    append_sv(dest, level_name);
    append_sv(dest, "] [");
    append_text_cleaned(dest, rec.target, ctx.redact_secrets);
    append_sv(dest, "] ");
    append_text_cleaned(dest, rec.event, ctx.redact_secrets);
    for (const BAASLogFieldView& f : rec.fields) {
        dest.push_back(' ');
        append_text_cleaned(dest, f.key, ctx.redact_secrets);
        dest.push_back('=');
        switch (f.kind) {
            case BAASLogFieldKind::STRING:
                append_json_escaped(dest, f.str_val, ctx.redact_secrets);
                break;
            case BAASLogFieldKind::INT64:
                append_i64(dest, f.i64_val);
                break;
            case BAASLogFieldKind::UINT64:
                append_u64(dest, f.u64_val);
                break;
            case BAASLogFieldKind::DOUBLE:
                append_double(dest, f.dbl_val, false);
                break;
            case BAASLogFieldKind::BOOL:
                append_sv(dest, f.bool_val ? "true" : "false");
                break;
        }
    }
    dest.push_back('\n');
}

std::string baas_format_drop_warning_line(
        std::chrono::system_clock::time_point now,
        const BAASLogFormatContext& ctx,
        BAASLogFormat format,
        std::uint64_t dropped
)
{
    spdlog::memory_buf_t buf;
    if (format == BAASLogFormat::JSONL) {
        append_sv(buf, "{\"source\":\"baas_cpp\",\"ts\":\"");
        append_iso8601_utc(buf, now);
        append_sv(buf, "\",\"level\":\"warn\",\"pid\":");
        append_i64(buf, ctx.pid);
        if (!ctx.role.empty()) {
            append_sv(buf, ",\"role\":");
            append_json_escaped(buf, ctx.role, ctx.redact_secrets);
        }
        append_sv(buf, ",\"target\":\"log.stderr\",\"event\":\"log.stderr_dropped\",\"fields\":{\"dropped\":");
        append_u64(buf, dropped);
        append_sv(buf, "}}\n");
    } else {
        buf.push_back('[');
        append_iso8601_utc(buf, now);
        append_sv(buf, "] [warn] [log.stderr] log.stderr_dropped dropped=");
        append_u64(buf, dropped);
        buf.push_back('\n');
    }
    return std::string(buf.data(), buf.size());
}

BAASLogFormatter::BAASLogFormatter(
        std::shared_ptr<const BAASLogFormatContext> ctx,
        BAASLogFormat format
)
    : ctx_(std::move(ctx)),
      format_(format)
{
}

void BAASLogFormatter::format(
        const spdlog::details::log_msg& msg,
        spdlog::memory_buf_t& dest
)
{
    if (ctx_) {
        baas_format_log_record(msg, *ctx_, format_, dest);
    }
}

std::unique_ptr<spdlog::formatter> BAASLogFormatter::clone() const
{
    return std::make_unique<BAASLogFormatter>(ctx_, format_);
}

BAAS_NAMESPACE_END
