#include "BAASLogInternal.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstdio>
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

void write_digits_fixed(
        char* out,
        int value,
        int width
) noexcept
{
    int v = value < 0 ? 0 : value;
    for (int i = width - 1; i >= 0; --i) {
        out[i] = static_cast<char>('0' + (v % 10));
        v /= 10;
    }
}

void append_iso8601_utc(
        std::string& dest,
        std::chrono::system_clock::time_point tp,
        BAASUtcTimestampCache& cache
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

    if (sec != cache.cached_sec) {
        const std::tm utc = to_utc_tm(static_cast<std::time_t>(sec));
        write_digits_fixed(cache.ymdhms.data() + 0, utc.tm_year + 1900, 4);
        cache.ymdhms[4] = '-';
        write_digits_fixed(cache.ymdhms.data() + 5, utc.tm_mon + 1, 2);
        cache.ymdhms[7] = '-';
        write_digits_fixed(cache.ymdhms.data() + 8, utc.tm_mday, 2);
        cache.ymdhms[10] = 'T';
        write_digits_fixed(cache.ymdhms.data() + 11, utc.tm_hour, 2);
        cache.ymdhms[13] = ':';
        write_digits_fixed(cache.ymdhms.data() + 14, utc.tm_min, 2);
        cache.ymdhms[16] = ':';
        write_digits_fixed(cache.ymdhms.data() + 17, utc.tm_sec, 2);
        cache.cached_sec = sec;
    }

    dest.append(cache.ymdhms.data(), cache.ymdhms.size());
    std::array<char, 5> tail{'.', '0', '0', '0', 'Z'};
    write_digits_fixed(tail.data() + 1, static_cast<int>(ms), 3);
    dest.append(tail.data(), tail.size());
}

template <typename Int>
void append_int(
        std::string& dest,
        Int value
)
{
    std::array<char, 32> buf{};
    const auto res = std::to_chars(buf.data(), buf.data() + buf.size(), value);
    if (res.ec == std::errc{}) {
        dest.append(buf.data(), static_cast<std::size_t>(res.ptr - buf.data()));
    } else {
        dest.push_back('0');
    }
}

void append_double(
        std::string& dest,
        double value,
        bool json_mode
)
{
    if (!std::isfinite(value)) {
        if (json_mode) {
            dest.append("null");
        } else if (std::isnan(value)) {
            dest.append("nan");
        } else {
            dest.append(std::signbit(value) ? "-inf" : "inf");
        }
        return;
    }
    std::array<char, 64> buf{};
#if defined(__cpp_lib_to_chars) && __cpp_lib_to_chars >= 201611L
    const auto res = std::to_chars(buf.data(), buf.data() + buf.size(), value);
    if (res.ec == std::errc{}) {
        dest.append(buf.data(), static_cast<std::size_t>(res.ptr - buf.data()));
        return;
    }
#endif
    const int written = std::snprintf(buf.data(), buf.size(), "%.17g", value);
    if (written > 0) {
        dest.append(
                buf.data(),
                std::min<std::size_t>(static_cast<std::size_t>(written), buf.size() - 1)
        );
    } else {
        dest.push_back('0');
    }
}

bool is_all_ascii(std::string_view input) noexcept
{
    for (const char ch : input) {
        if (static_cast<unsigned char>(ch) >= 0x80u) {
            return false;
        }
    }
    return true;
}

// Single-pass longest-match-first redaction; zero allocations when no secret occurs.
std::string_view clean_and_redact(
        std::string_view input,
        const std::vector<std::string>& secrets,
        std::string& scratch
)
{
    std::string_view cleaned = input;
    if (!is_all_ascii(input) && !BAASTextUtil::validate_utf8(input).ok) {
        scratch = BAASTextUtil::sanitize_utf8(input);
        cleaned = scratch;
    }
    if (secrets.empty() || cleaned.empty()) {
        return cleaned;
    }

    bool any_match = false;
    for (const std::string& secret : secrets) {
        if (!secret.empty() && cleaned.find(secret) != std::string_view::npos) {
            any_match = true;
            break;
        }
    }
    if (!any_match) {
        return cleaned;
    }

    // Secrets are pre-sorted descending by length; scan once so [REDACTED] is never re-scanned.
    std::string redacted;
    redacted.reserve(cleaned.size() + 32);
    std::size_t pos = 0;
    while (pos < cleaned.size()) {
        std::size_t best_pos = std::string_view::npos;
        std::size_t best_len = 0;
        for (const std::string& secret : secrets) {
            if (secret.empty()) {
                continue;
            }
            const std::size_t found = cleaned.find(secret, pos);
            if (found == std::string_view::npos) {
                continue;
            }
            if (best_pos == std::string_view::npos || found < best_pos ||
                (found == best_pos && secret.size() > best_len)) {
                best_pos = found;
                best_len = secret.size();
            }
        }
        if (best_pos == std::string_view::npos) {
            redacted.append(cleaned.data() + pos, cleaned.size() - pos);
            break;
        }
        if (best_pos > pos) {
            redacted.append(cleaned.data() + pos, best_pos - pos);
        }
        redacted.append("[REDACTED]");
        pos = best_pos + best_len;
    }
    scratch.swap(redacted);
    return scratch;
}

void append_json_escaped(
        std::string& dest,
        std::string_view input,
        const std::vector<std::string>& secrets,
        std::string& scratch,
        bool escape_del = false
)
{
    const std::string_view cleaned = clean_and_redact(input, secrets, scratch);
    dest.push_back('"');
    constexpr char kHex[] = "0123456789abcdef";
    const char* data = cleaned.data();
    const std::size_t len = cleaned.size();
    std::size_t run_start = 0;

    for (std::size_t i = 0; i < len; ++i) {
        const auto byte = static_cast<unsigned char>(data[i]);
        if (byte >= 0x20u && byte != '"' && byte != '\\' && (!escape_del || byte != 0x7Fu)) {
            continue;
        }
        if (i > run_start) {
            dest.append(data + run_start, i - run_start);
        }
        switch (byte) {
            case '"':
                dest.append("\\\"");
                break;
            case '\\':
                dest.append("\\\\");
                break;
            case '\b':
                dest.append("\\b");
                break;
            case '\f':
                dest.append("\\f");
                break;
            case '\n':
                dest.append("\\n");
                break;
            case '\r':
                dest.append("\\r");
                break;
            case '\t':
                dest.append("\\t");
                break;
            default: {
                const std::array<char, 6> esc = {
                        '\\', 'u', '0', '0', kHex[byte >> 4u], kHex[byte & 0x0Fu]
                };
                dest.append(esc.data(), esc.size());
                break;
            }
        }
        run_start = i + 1;
    }
    if (run_start < len) {
        dest.append(data + run_start, len - run_start);
    }
    dest.push_back('"');
}

void append_text_cleaned(
        std::string& dest,
        std::string_view input,
        const std::vector<std::string>& secrets,
        std::string& scratch
)
{
    const std::string_view cleaned = clean_and_redact(input, secrets, scratch);
    const char* data = cleaned.data();
    const std::size_t len = cleaned.size();
    std::size_t run_start = 0;

    for (std::size_t i = 0; i < len; ++i) {
        const auto byte = static_cast<unsigned char>(data[i]);
        if (byte >= 0x20u && byte != 0x7Fu) {
            continue;
        }
        if (i > run_start) {
            dest.append(data + run_start, i - run_start);
        }
        dest.push_back(' ');
        run_start = i + 1;
    }
    if (run_start < len) {
        dest.append(data + run_start, len - run_start);
    }
}

void append_field_value(
        std::string& dest,
        const BAASLogRecord& record,
        const BAASLogRecordField& field,
        const std::vector<std::string>& secrets,
        bool json_mode,
        std::string& scratch
)
{
    switch (field.kind) {
        case BAASLogFieldKind::STRING:
            append_json_escaped(dest, record.field_str(field), secrets, scratch, !json_mode);
            break;
        case BAASLogFieldKind::INT64:
            append_int(dest, field.i64_val);
            break;
        case BAASLogFieldKind::UINT64:
            append_int(dest, field.u64_val);
            break;
        case BAASLogFieldKind::DOUBLE:
            append_double(dest, field.dbl_val, json_mode);
            break;
        case BAASLogFieldKind::BOOL:
            dest.append(field.bool_val ? "true" : "false");
            break;
    }
}

} // namespace

void baas_prepare_format_context(BAASLogFormatContext& ctx)
{
    ctx.jsonl_meta_suffix.clear();
    ctx.jsonl_meta_suffix.reserve(96);
    std::string scratch;

    ctx.jsonl_meta_suffix.append("\",\"pid\":");
    append_int(ctx.jsonl_meta_suffix, ctx.pid);
    if (!ctx.role.empty()) {
        ctx.jsonl_meta_suffix.append(",\"role\":");
        append_json_escaped(ctx.jsonl_meta_suffix, ctx.role, ctx.redact_secrets, scratch);
    }
    if (!ctx.config_id.empty()) {
        ctx.jsonl_meta_suffix.append(",\"config_id\":");
        append_json_escaped(ctx.jsonl_meta_suffix, ctx.config_id, ctx.redact_secrets, scratch);
    }
    if (!ctx.run_id.empty()) {
        ctx.jsonl_meta_suffix.append(",\"run_id\":");
        append_json_escaped(ctx.jsonl_meta_suffix, ctx.run_id, ctx.redact_secrets, scratch);
    }
}

void baas_format_log_record(
        const BAASLogRecord& record,
        const BAASLogFormatContext& ctx,
        BAASLogFormat format,
        BAASUtcTimestampCache& ts_cache,
        std::string& scratch,
        std::string& dest
)
{
    const std::string_view level_name = baas_log_level_name(record.level);
    if (format == BAASLogFormat::JSONL) {
        dest.append("{\"source\":\"baas_cpp\",\"ts\":\"");
        append_iso8601_utc(dest, record.timestamp, ts_cache);
        dest.append("\",\"level\":\"");
        dest.append(level_name);
        dest.append(ctx.jsonl_meta_suffix);
        dest.append(",\"target\":");
        append_json_escaped(dest, record.target_view(), ctx.redact_secrets, scratch);
        dest.append(",\"event\":");
        append_json_escaped(dest, record.event_view(), ctx.redact_secrets, scratch);
        dest.append(",\"fields\":{");
        for (std::size_t i = 0; i < record.fields.size(); ++i) {
            if (i > 0) {
                dest.push_back(',');
            }
            const BAASLogRecordField& field = record.fields[i];
            append_json_escaped(dest, record.field_key(field), ctx.redact_secrets, scratch);
            dest.push_back(':');
            append_field_value(dest, record, field, ctx.redact_secrets, true, scratch);
        }
        dest.append("}}\n");
        return;
    }

    dest.push_back('[');
    append_iso8601_utc(dest, record.timestamp, ts_cache);
    dest.append("] [");
    dest.append(level_name);
    dest.append("] [");
    append_text_cleaned(dest, record.target_view(), ctx.redact_secrets, scratch);
    dest.append("] ");
    append_text_cleaned(dest, record.event_view(), ctx.redact_secrets, scratch);
    for (const BAASLogRecordField& field : record.fields) {
        dest.push_back(' ');
        append_text_cleaned(dest, record.field_key(field), ctx.redact_secrets, scratch);
        dest.push_back('=');
        append_field_value(dest, record, field, ctx.redact_secrets, false, scratch);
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
    constexpr std::string_view kTarget = "log.stderr";
    constexpr std::string_view kEvent = "log.stderr_dropped";
    constexpr std::string_view kKey = "dropped";

    BAASLogRecord rec;
    rec.timestamp = now;
    rec.level = BAASLogLevel::WARN;
    rec.target_len = kTarget.size();
    rec.event_len = kEvent.size();
    rec.text_blob.reserve(kTarget.size() + kEvent.size() + kKey.size());
    rec.text_blob.append(kTarget);
    rec.text_blob.append(kEvent);

    BAASLogRecordField field{};
    field.key_offset = rec.text_blob.size();
    field.key_len = kKey.size();
    rec.text_blob.append(kKey);
    field.kind = BAASLogFieldKind::UINT64;
    field.u64_val = dropped;
    rec.fields.push_back(field);

    BAASUtcTimestampCache ts_cache;
    std::string scratch;
    std::string out;
    out.reserve(256);
    baas_format_log_record(rec, ctx, format, ts_cache, scratch, out);
    return out;
}

BAAS_NAMESPACE_END
