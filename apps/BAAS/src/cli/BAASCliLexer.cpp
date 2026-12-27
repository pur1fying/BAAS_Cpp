#include "cli/BAASCliLexer.h"

BAAS_NAMESPACE_BEGIN

namespace {

bool is_ascii_digit(char ch) noexcept
{
    return ch >= '0' && ch <= '9';
}

} // namespace

BAASCliLexer::BAASCliLexer(
        std::span<const std::string> args,
        std::size_t start_index
) noexcept
    : args_(args),
      index_(start_index <= args.size() ? start_index : args.size())
{
}

bool BAASCliLexer::has_next() const noexcept
{
    if (index_ >= args_.size()) {
        return false;
    }
    if (!after_double_dash_ && args_[index_] == "--") {
        return index_ + 1 < args_.size();
    }
    return true;
}

BAASCliToken BAASCliLexer::next() noexcept
{
    while (index_ < args_.size()) {
        const std::size_t arg_index = index_++;
        const std::string_view raw(args_[arg_index]);

        if (!after_double_dash_ && raw == "--") {
            after_double_dash_ = true;
            continue;
        }

        if (after_double_dash_) {
            return BAASCliToken{
                .kind = BAASCliTokenKind::POSITIONAL,
                .raw = raw,
                .name = raw,
                .inline_value = {},
                .has_inline_value = false,
                .after_double_dash = true,
                .arg_index = arg_index
            };
        }

        if (raw.size() >= 2 && raw[0] == '-' && raw[1] == '-') {
            const std::size_t eq_pos = raw.find('=');
            const bool has_eq = (eq_pos != std::string_view::npos);
            return BAASCliToken{
                .kind = BAASCliTokenKind::LONG_OPTION,
                .raw = raw,
                .name = has_eq ? raw.substr(0, eq_pos) : raw,
                .inline_value = has_eq ? raw.substr(eq_pos + 1) : std::string_view{},
                .has_inline_value = has_eq,
                .after_double_dash = false,
                .arg_index = arg_index
            };
        }

        if (raw.size() >= 2 && raw[0] == '-' && !is_ascii_digit(raw[1])) {
            const std::size_t eq_pos = raw.find('=');
            const bool has_eq = (eq_pos != std::string_view::npos);
            return BAASCliToken{
                .kind = BAASCliTokenKind::SHORT_OPTION,
                .raw = raw,
                .name = has_eq ? raw.substr(0, eq_pos) : raw,
                .inline_value = has_eq ? raw.substr(eq_pos + 1) : std::string_view{},
                .has_inline_value = has_eq,
                .after_double_dash = false,
                .arg_index = arg_index
            };
        }

        return BAASCliToken{
            .kind = BAASCliTokenKind::POSITIONAL,
            .raw = raw,
            .name = raw,
            .inline_value = {},
            .has_inline_value = false,
            .after_double_dash = false,
            .arg_index = arg_index
        };
    }

    return BAASCliToken{};
}

bool BAASCliLexer::take_value(
        const BAASCliToken& option_token,
        std::string_view& out_value
) noexcept
{
    if (option_token.has_inline_value) {
        out_value = option_token.inline_value;
        return true;
    }
    if (index_ >= args_.size()) {
        out_value = {};
        return false;
    }

    const std::string_view candidate(args_[index_]);
    if (!after_double_dash_ && candidate.starts_with("--")) {
        out_value = {};
        return false;
    }

    ++index_;
    out_value = candidate;
    return true;
}

BAAS_NAMESPACE_END
