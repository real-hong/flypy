#include "embedded_resources.hpp"

extern "C" {
extern const unsigned char flypy_sys_dict_start[];
extern const unsigned char flypy_sys_dict_end[];
extern const unsigned char flypy_font16_start[];
extern const unsigned char flypy_font16_end[];
}

namespace flypy::embedded {

std::span<const std::byte> system_dictionary_bytes() noexcept {
    const auto sz = static_cast<std::size_t>(flypy_sys_dict_end - flypy_sys_dict_start);
    return std::span<const std::byte>(reinterpret_cast<const std::byte*>(flypy_sys_dict_start), sz);
}

std::span<const std::byte> fallback_font_16_bytes() noexcept {
    const auto sz = static_cast<std::size_t>(flypy_font16_end - flypy_font16_start);
    return std::span<const std::byte>(reinterpret_cast<const std::byte*>(flypy_font16_start), sz);
}

} // namespace flypy::embedded
