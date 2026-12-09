#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace flypy::utf8 {

// Decodes next UTF-8 codepoint and advances `sv`. Returns U+FFFD on invalid sequence.
[[nodiscard]] char32_t decode_next(std::string_view& sv) noexcept;

// Appends UTF-8 encoding of `cp` to `out`.
void encode_append(char32_t cp, std::string& out);

[[nodiscard]] std::string encode_one(char32_t cp);

[[nodiscard]] std::size_t codepoint_count(std::string_view sv) noexcept;

[[nodiscard]] std::vector<char32_t> to_codepoints(std::string_view sv);

[[nodiscard]] bool is_valid(std::string_view sv) noexcept;

// Terminal display column width (CJK & wide symbols = 2, ASCII = 1, control = 0)
[[nodiscard]] int char_display_width(char32_t cp) noexcept;

[[nodiscard]] int display_width(std::string_view sv) noexcept;

// Returns prefix of `sv` whose display width <= `max_cols` without splitting UTF-8 characters.
[[nodiscard]] std::string_view truncate_to_cols(std::string_view sv, int max_cols) noexcept;

} // namespace flypy::utf8
