#include "core/utf8.hpp"

namespace flypy::utf8 {

char32_t decode_next(std::string_view& sv) noexcept {
    if (sv.empty()) {
        return 0;
    }
    const auto b0 = static_cast<std::uint8_t>(sv[0]);
    if (b0 < 0x80u) {
        sv.remove_prefix(1);
        return static_cast<char32_t>(b0);
    }
    if ((b0 & 0xE0u) == 0xC0u) {
        if (sv.size() < 2) {
            sv.remove_prefix(1);
            return U'\uFFFD';
        }
        const auto b1 = static_cast<std::uint8_t>(sv[1]);
        if ((b1 & 0xC0u) != 0x80u) {
            sv.remove_prefix(1);
            return U'\uFFFD';
        }
        const char32_t cp = (static_cast<char32_t>(b0 & 0x1Fu) << 6) | static_cast<char32_t>(b1 & 0x3Fu);
        if (cp < 0x80u) {
            sv.remove_prefix(1);
            return U'\uFFFD';
        }
        sv.remove_prefix(2);
        return cp;
    }
    if ((b0 & 0xF0u) == 0xE0u) {
        if (sv.size() < 3) {
            sv.remove_prefix(1);
            return U'\uFFFD';
        }
        const auto b1 = static_cast<std::uint8_t>(sv[1]);
        const auto b2 = static_cast<std::uint8_t>(sv[2]);
        if ((b1 & 0xC0u) != 0x80u || (b2 & 0xC0u) != 0x80u) {
            sv.remove_prefix(1);
            return U'\uFFFD';
        }
        const char32_t cp = (static_cast<char32_t>(b0 & 0x0Fu) << 12) |
                            (static_cast<char32_t>(b1 & 0x3Fu) << 6) |
                            static_cast<char32_t>(b2 & 0x3Fu);
        if (cp < 0x800u || (cp >= 0xD800u && cp <= 0xDFFFu)) {
            sv.remove_prefix(1);
            return U'\uFFFD';
        }
        sv.remove_prefix(3);
        return cp;
    }
    if ((b0 & 0xF8u) == 0xF0u) {
        if (sv.size() < 4) {
            sv.remove_prefix(1);
            return U'\uFFFD';
        }
        const auto b1 = static_cast<std::uint8_t>(sv[1]);
        const auto b2 = static_cast<std::uint8_t>(sv[2]);
        const auto b3 = static_cast<std::uint8_t>(sv[3]);
        if ((b1 & 0xC0u) != 0x80u || (b2 & 0xC0u) != 0x80u || (b3 & 0xC0u) != 0x80u) {
            sv.remove_prefix(1);
            return U'\uFFFD';
        }
        const char32_t cp = (static_cast<char32_t>(b0 & 0x07u) << 18) |
                            (static_cast<char32_t>(b1 & 0x3Fu) << 12) |
                            (static_cast<char32_t>(b2 & 0x3Fu) << 6) |
                            static_cast<char32_t>(b3 & 0x3Fu);
        if (cp < 0x10000u || cp > 0x10FFFFu) {
            sv.remove_prefix(1);
            return U'\uFFFD';
        }
        sv.remove_prefix(4);
        return cp;
    }
    sv.remove_prefix(1);
    return U'\uFFFD';
}

void encode_append(char32_t cp, std::string& out) {
    if (cp < 0x80u) {
        out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800u) {
        out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else if (cp < 0x10000u) {
        if (cp >= 0xD800u && cp <= 0xDFFFu) {
            cp = U'\uFFFD';
        }
        out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else if (cp <= 0x10FFFFu) {
        out.push_back(static_cast<char>(0xF0u | (cp >> 18)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else {
        encode_append(U'\uFFFD', out);
    }
}

std::string encode_one(char32_t cp) {
    std::string s;
    encode_append(cp, s);
    return s;
}

std::size_t codepoint_count(std::string_view sv) noexcept {
    std::size_t n = 0;
    while (!sv.empty()) {
        (void)decode_next(sv);
        ++n;
    }
    return n;
}

std::vector<char32_t> to_codepoints(std::string_view sv) {
    std::vector<char32_t> out;
    out.reserve(sv.size() / 2 + 1);
    while (!sv.empty()) {
        out.push_back(decode_next(sv));
    }
    return out;
}

bool is_valid(std::string_view sv) noexcept {
    while (!sv.empty()) {
        const std::size_t before = sv.size();
        const char32_t cp = decode_next(sv);
        if (cp == U'\uFFFD' && (before - sv.size()) == 1) {
            return false;
        }
    }
    return true;
}

int char_display_width(char32_t cp) noexcept {
    if (cp < 0x20u || (cp >= 0x7Fu && cp < 0xA0u)) {
        return 0;
    }
    if ((cp >= 0x1100u && cp <= 0x115Fu) ||
        (cp >= 0x2E80u && cp <= 0xA4CFu && cp != 0x303Fu) ||
        (cp >= 0xAC00u && cp <= 0xD7A3u) ||
        (cp >= 0xF900u && cp <= 0xFAFFu) ||
        (cp >= 0xFE10u && cp <= 0xFE6Fu) ||
        (cp >= 0xFF01u && cp <= 0xFF60u) ||
        (cp >= 0xFFE0u && cp <= 0xFFE6u) ||
        (cp >= 0x1F300u && cp <= 0x1F9FFu) ||
        (cp >= 0x20000u && cp <= 0x3FFFDu) ||
        // Conservatively count East-Asian ambiguous punctuation as 2 cols to prevent terminal wrap
        (cp >= 0x2014u && cp <= 0x2026u)) {
        return 2;
    }
    return 1;
}

int display_width(std::string_view sv) noexcept {
    int total = 0;
    while (!sv.empty()) {
        total += char_display_width(decode_next(sv));
    }
    return total;
}

std::string_view truncate_to_cols(std::string_view sv, int max_cols) noexcept {
    if (max_cols <= 0) return {};
    const char* start = sv.data();
    std::string_view rem = sv;
    int used = 0;
    while (!rem.empty()) {
        std::string_view prev = rem;
        const int w = char_display_width(decode_next(rem));
        if (used + w > max_cols) {
            return std::string_view(start, static_cast<std::size_t>(prev.data() - start));
        }
        used += w;
    }
    return sv;
}

} // namespace flypy::utf8
