#pragma once

#include <optional>
#include <string>

namespace flypy {

class PunctuationEngine {
public:
    PunctuationEngine() = default;

    void reset_context() noexcept {
        last_was_ascii_digit_ = false;
    }

    void reset_quotes() noexcept {
        double_quote_open_ = false;
        single_quote_open_ = false;
    }

    void notify_ascii_digit_output() noexcept {
        last_was_ascii_digit_ = true;
    }

    void notify_non_digit_action() noexcept {
        last_was_ascii_digit_ = false;
    }

    [[nodiscard]] bool last_was_ascii_digit() const noexcept {
        return last_was_ascii_digit_;
    }

    // Translates an ASCII punctuation key pressed in Chinese mode.
    // Returns std::nullopt when the key should pass through untouched as half-width ASCII
    // (e.g. '.' or ':' immediately after an ASCII digit like "3.14", "192.168.1.1", "12:30", or '-' / '=').
    [[nodiscard]] std::optional<std::string> translate(char ascii_ch, bool full_width_enabled = true);

private:
    bool double_quote_open_ = false;
    bool single_quote_open_ = false;
    bool last_was_ascii_digit_ = false;
};

} // namespace flypy
