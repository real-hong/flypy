#pragma once

#include <cstddef>
#include <span>

namespace flypy::embedded {

[[nodiscard]] std::span<const std::byte> system_dictionary_bytes() noexcept;
[[nodiscard]] std::span<const std::byte> fallback_font_16_bytes() noexcept;

} // namespace flypy::embedded
