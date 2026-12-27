#ifndef BAAS_CPP_APPS_BAAS_CLI_BAASCLILEXER_H_
#define BAAS_CPP_APPS_BAAS_CLI_BAASCLILEXER_H_

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

#include "core_defines.h"

BAAS_NAMESPACE_BEGIN

enum class BAASCliTokenKind : std::uint8_t {
    END = 0,
    LONG_OPTION = 1,
    SHORT_OPTION = 2,
    POSITIONAL = 3
};

struct BAASCliToken {
    BAASCliTokenKind kind = BAASCliTokenKind::END;
    std::string_view raw;
    std::string_view name;
    std::string_view inline_value;
    bool has_inline_value = false;
    bool after_double_dash = false;
    std::size_t arg_index = 0;
};

// Schema-free pure token cursor over UTF-8 CLI arguments.
class BAASCliLexer {
public:
    explicit BAASCliLexer(
            std::span<const std::string> args,
            std::size_t start_index = 0
    ) noexcept;

    [[nodiscard]] bool has_next() const noexcept;

    [[nodiscard]] bool after_double_dash() const noexcept
    {
        return after_double_dash_;
    }

    [[nodiscard]] BAASCliToken next() noexcept;

    // Consumes the option value from either an inline "=value" or the next argv element.
    // Returns false when no valid value token is available (e.g. end-of-args or next "--...").
    [[nodiscard]] bool take_value(
            const BAASCliToken& option_token,
            std::string_view& out_value
    ) noexcept;

private:
    std::span<const std::string> args_;
    std::size_t index_ = 0;
    bool after_double_dash_ = false;
};

BAAS_NAMESPACE_END

#endif // BAAS_CPP_APPS_BAAS_CLI_BAASCLILEXER_H_
