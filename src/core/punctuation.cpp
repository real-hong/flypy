#include "core/punctuation.hpp"

namespace flypy {

std::optional<std::string> PunctuationEngine::translate(char ascii_ch, bool full_width_enabled) {
    if (!full_width_enabled) {
        last_was_ascii_digit_ = false;
        return std::nullopt;
    }

    // Smart decimal / IPv4 / time rule: after '0'..'9', keep '.' and ':' half-width ASCII
    if (last_was_ascii_digit_ && (ascii_ch == '.' || ascii_ch == ':')) {
        last_was_ascii_digit_ = false;
        return std::nullopt;
    }

    last_was_ascii_digit_ = false;

    switch (ascii_ch) {
        case ',': return "，";
        case '.': return "。";
        case '?': return "？";
        case '!': return "！";
        case ';': return "；";
        case ':': return "：";
        case '\\': return "、";
        case '^': return "……";
        case '_': return "——";
        case '$': return "￥";
        case '`': return "·";
        case '<': return "《";
        case '>': return "》";
        case '(': return "（";
        case ')': return "）";
        case '[': return "【";
        case ']': return "】";
        case '"': {
            double_quote_open_ = !double_quote_open_;
            return double_quote_open_ ? "“" : "”";
        }
        case '\'': {
            single_quote_open_ = !single_quote_open_;
            return single_quote_open_ ? "‘" : "’";
        }
        default:
            return std::nullopt;
    }
}

} // namespace flypy
