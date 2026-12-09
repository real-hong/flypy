#pragma once

#include "core/ime_session.hpp"
#include "ui/font_engine.hpp"

#include <cstdint>
#include <vector>

namespace flypy {

struct PopupGeometry {
    int x = 0;
    int y = 0;
    int width = 0;
    int height = 0;
    bool flipped_above_cursor = false;
};

struct X11PixelFormatSpec {
    std::uint8_t bits_per_pixel = 32;  // 16 (RGB565 VNC), 24, or 32
    std::uint8_t scanline_pad = 32;    // 8, 16, or 32
    bool msb_first = false;            // false = LSBFirst (0), true = MSBFirst (1)
    std::uint32_t red_mask = 0x00FF0000u;
    std::uint32_t green_mask = 0x0000FF00u;
    std::uint32_t blue_mask = 0x000000FFu;
};

struct RenderedFrame {
    int width = 0;
    int height = 0;
    // 32-bit 0xFFRRGGBB pixels (row-major, width * height)
    std::vector<std::uint32_t> argb_pixels;

    [[nodiscard]] std::vector<std::uint8_t>
    pack_zpixmap(const X11PixelFormatSpec& fmt) const;
};

class CandidateRenderer {
public:
    explicit CandidateRenderer(FontEngine& font) noexcept : font_(font) {}

    [[nodiscard]] RenderedFrame
    render(const PreeditView& view, bool dark_theme = true);

    [[nodiscard]] static PopupGeometry
    compute_popup_geometry(int spot_x, int spot_y, int cursor_line_h,
                           int popup_w, int popup_h,
                           int screen_w, int screen_h) noexcept;

private:
    FontEngine& font_;
};

} // namespace flypy
