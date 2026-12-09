#include "ui/candidate_renderer.hpp"
#include "core/utf8.hpp"

#include <algorithm>
#include <bit>
#include <string>

namespace flypy {

namespace {

struct ThemeColors {
    std::uint32_t bg;
    std::uint32_t border;
    std::uint32_t badge_bg;
    std::uint32_t badge_fg;
    std::uint32_t preedit_fg;
    std::uint32_t cursor_fg;
    std::uint32_t page_fg;
    std::uint32_t cand_fg;
    std::uint32_t cand_label_fg;
    std::uint32_t hi_bg;
    std::uint32_t hi_fg;
    std::uint32_t hi_label_fg;
};

constexpr ThemeColors kDarkTheme{
    .bg = 0xFF1E222Au,
    .border = 0xFF3E4656u,
    .badge_bg = 0xFF2B7DE9u,
    .badge_fg = 0xFFFFFFFFu,
    .preedit_fg = 0xFFE5E9F0u,
    .cursor_fg = 0xFF61AFEFu,
    .page_fg = 0xFF818B99u,
    .cand_fg = 0xFFD8DEE9u,
    .cand_label_fg = 0xFF8892A0u,
    .hi_bg = 0xFF2B7DE9u,
    .hi_fg = 0xFFFFFFFFu,
    .hi_label_fg = 0xFFDCEBFFu,
};

constexpr ThemeColors kLightTheme{
    .bg = 0xFFF9FAFCu,
    .border = 0xFFC8D0DCu,
    .badge_bg = 0xFF1A66CCu,
    .badge_fg = 0xFFFFFFFFu,
    .preedit_fg = 0xFF1F242Du,
    .cursor_fg = 0xFF1A66CCu,
    .page_fg = 0xFF7A8494u,
    .cand_fg = 0xFF232832u,
    .cand_label_fg = 0xFF6E7888u,
    .hi_bg = 0xFF1A66CCu,
    .hi_fg = 0xFFFFFFFFu,
    .hi_label_fg = 0xFFE3EEFFu,
};

inline std::uint32_t blend_pixel(std::uint32_t dst, std::uint32_t src_rgb, std::uint8_t alpha) noexcept {
    if (alpha == 0) return dst;
    if (alpha == 255) return 0xFF000000u | (src_rgb & 0x00FFFFFFu);
    const std::uint32_t a = alpha;
    const std::uint32_t ia = 255u - a;
    const std::uint32_t dr = (dst >> 16) & 0xFFu;
    const std::uint32_t dg = (dst >> 8) & 0xFFu;
    const std::uint32_t db = dst & 0xFFu;
    const std::uint32_t sr = (src_rgb >> 16) & 0xFFu;
    const std::uint32_t sg = (src_rgb >> 8) & 0xFFu;
    const std::uint32_t sb = src_rgb & 0xFFu;
    const std::uint32_t r = (sr * a + dr * ia + 127u) / 255u;
    const std::uint32_t g = (sg * a + dg * ia + 127u) / 255u;
    const std::uint32_t b = (sb * a + db * ia + 127u) / 255u;
    return 0xFF000000u | (r << 16) | (g << 8) | b;
}

void fill_rect(RenderedFrame& fb, int x0, int y0, int w, int h, std::uint32_t color) {
    const int x1 = std::min(fb.width, x0 + w);
    const int y1 = std::min(fb.height, y0 + h);
    x0 = std::max(0, x0);
    y0 = std::max(0, y0);
    for (int y = y0; y < y1; ++y) {
        auto* row = fb.argb_pixels.data() + static_cast<std::size_t>(y * fb.width);
        for (int x = x0; x < x1; ++x) {
            row[x] = color;
        }
    }
}

void fill_rounded_rect(RenderedFrame& fb, int x0, int y0, int w, int h, int radius, std::uint32_t color) {
    if (w <= 0 || h <= 0) return;
    radius = std::clamp(radius, 0, std::min(w, h) / 2);
    for (int dy = 0; dy < h; ++dy) {
        const int py = y0 + dy;
        if (py < 0 || py >= fb.height) continue;
        int inset = 0;
        if (dy < radius) {
            const int d = radius - dy;
            while ((radius - inset) * (radius - inset) + d * d > radius * radius && inset < radius) {
                ++inset;
            }
        } else if (dy >= h - radius) {
            const int d = dy - (h - 1 - radius);
            while ((radius - inset) * (radius - inset) + d * d > radius * radius && inset < radius) {
                ++inset;
            }
        }
        const int lx = std::max(0, x0 + inset);
        const int rx = std::min(fb.width, x0 + w - inset);
        auto* row = fb.argb_pixels.data() + static_cast<std::size_t>(py * fb.width);
        for (int px = lx; px < rx; ++px) {
            row[px] = color;
        }
    }
}

int draw_utf8_text(RenderedFrame& fb, FontEngine& font, std::string_view text,
                   int pen_x, int baseline_y, std::uint32_t fg_color) {
    while (!text.empty()) {
        const char32_t cp = utf8::decode_next(text);
        const GlyphBitmap& g = font.render_codepoint(cp);
        if (g.width > 0 && g.height > 0 && !g.alpha.empty()) {
            const int gx0 = pen_x + g.bearing_x;
            const int gy0 = baseline_y - g.bearing_y;
            for (int r = 0; r < g.height; ++r) {
                const int py = gy0 + r;
                if (py < 0 || py >= fb.height) continue;
                auto* dst_row = fb.argb_pixels.data() + static_cast<std::size_t>(py * fb.width);
                const auto* src_row = g.alpha.data() + static_cast<std::size_t>(r * g.width);
                for (int c = 0; c < g.width; ++c) {
                    const int px = gx0 + c;
                    if (px < 0 || px >= fb.width) continue;
                    const std::uint8_t a = src_row[c];
                    if (a > 0) {
                        dst_row[px] = blend_pixel(dst_row[px], fg_color, a);
                    }
                }
            }
        }
        pen_x += g.advance_x;
    }
    return pen_x;
}

[[nodiscard]] std::uint32_t scale_channel_to_mask(std::uint32_t val8, std::uint32_t mask) noexcept {
    if (mask == 0) return 0;
    const int shift = std::countr_zero(mask);
    const int bits = std::popcount(mask);
    if (bits >= 8) {
        return (val8 << (shift + bits - 8)) & mask;
    }
    // Scale 8-bit 0..255 down to `bits` (e.g. 5-bit or 6-bit for 16bpp RGB565 VNC)
    const std::uint32_t max_out = (1u << bits) - 1u;
    const std::uint32_t scaled = (val8 * max_out + 127u) / 255u;
    return (scaled << shift) & mask;
}

} // namespace

RenderedFrame CandidateRenderer::render(const PreeditView& view, bool dark_theme) {
    RenderedFrame fb;
    if (!view.visible) {
        return fb;
    }

    const ThemeColors& th = dark_theme ? kDarkTheme : kLightTheme;
    const int line_h = font_.line_height_px();
    const int asc = font_.ascent_px();
    constexpr int kPadX = 10;
    constexpr int kPadY = 7;
    constexpr int kRowGap = 6;
    constexpr int kCandGap = 12;

    const std::string badge_str = view.temp_english ? "英" : "鹤";
    const std::string preedit_str = view.selected_prefix + view.segmented_code;
    std::string page_str;
    if (view.total_pages > 1) {
        page_str = "[" + std::to_string(view.page_index + 1) + "/" + std::to_string(view.total_pages) + "]";
    }

    const int badge_text_w = font_.measure_utf8_width(badge_str);
    const int badge_box_w = badge_text_w + 10;
    const int preedit_w = font_.measure_utf8_width(preedit_str);
    const int page_w = page_str.empty() ? 0 : (font_.measure_utf8_width(page_str) + 12);

    const int top_row_w = kPadX * 2 + badge_box_w + 8 + preedit_w + 6 + page_w;

    struct CandMeasure {
        std::string label;
        int label_w = 0;
        int text_w = 0;
        int box_w = 0;
    };
    std::vector<CandMeasure> cmeasures;
    cmeasures.reserve(view.page_candidates.size());

    int bottom_row_w = kPadX * 2;
    for (std::size_t i = 0; i < view.page_candidates.size(); ++i) {
        CandMeasure cm;
        cm.label = std::to_string(view.page_candidates[i].label_index) + ".";
        cm.label_w = font_.measure_utf8_width(cm.label);
        cm.text_w = font_.measure_utf8_width(view.page_candidates[i].text);
        cm.box_w = cm.label_w + 2 + cm.text_w + 10;
        bottom_row_w += cm.box_w + (i > 0 ? kCandGap - 6 : 0);
        cmeasures.push_back(std::move(cm));
    }

    const bool has_bottom = !view.page_candidates.empty();
    fb.width = std::clamp(std::max(top_row_w, has_bottom ? bottom_row_w : 0), 100, 1400);
    fb.height = kPadY * 2 + line_h + 4 + (has_bottom ? (kRowGap + line_h + 4) : 0);
    fb.argb_pixels.assign(static_cast<std::size_t>(fb.width * fb.height), th.bg);

    // Draw 1px outer border
    fill_rect(fb, 0, 0, fb.width, 1, th.border);
    fill_rect(fb, 0, fb.height - 1, fb.width, 1, th.border);
    fill_rect(fb, 0, 0, 1, fb.height, th.border);
    fill_rect(fb, fb.width - 1, 0, 1, fb.height, th.border);

    // Row 1: Badge + Preedit + Cursor + Page Indicator
    const int row1_top = kPadY;
    const int row1_base = row1_top + 2 + asc;
    fill_rounded_rect(fb, kPadX, row1_top, badge_box_w, line_h + 2, 4, th.badge_bg);
    (void)draw_utf8_text(fb, font_, badge_str, kPadX + 5, row1_base, th.badge_fg);

    const int pre_x = kPadX + badge_box_w + 8;
    const int after_pre_x = draw_utf8_text(fb, font_, preedit_str, pre_x, row1_base, th.preedit_fg);
    // Caret bar
    fill_rect(fb, after_pre_x + 2, row1_top + 2, 2, line_h - 2, th.cursor_fg);

    if (!page_str.empty()) {
        const int px = fb.width - kPadX - font_.measure_utf8_width(page_str);
        if (px > after_pre_x + 8) {
            (void)draw_utf8_text(fb, font_, page_str, px, row1_base, th.page_fg);
        }
    }

    // Row 2: Horizontal Candidate Pills
    if (has_bottom) {
        const int row2_top = row1_top + line_h + 4 + kRowGap;
        const int row2_base = row2_top + 2 + asc;
        int cx = kPadX;
        for (std::size_t i = 0; i < view.page_candidates.size(); ++i) {
            const auto& cand = view.page_candidates[i];
            const auto& cm = cmeasures[i];
            if (cx + cm.box_w > fb.width - kPadX + 4 && i > 0) break;

            if (cand.highlighted) {
                fill_rounded_rect(fb, cx, row2_top, cm.box_w, line_h + 2, 4, th.hi_bg);
            }
            const std::uint32_t lcol = cand.highlighted ? th.hi_label_fg : th.cand_label_fg;
            const std::uint32_t tcol = cand.highlighted ? th.hi_fg : th.cand_fg;

            const int tx = draw_utf8_text(fb, font_, cm.label, cx + 5, row2_base, lcol);
            (void)draw_utf8_text(fb, font_, cand.text, tx + 2, row2_base, tcol);
            cx += cm.box_w + (kCandGap - 6);
        }
    }

    return fb;
}

PopupGeometry CandidateRenderer::compute_popup_geometry(int spot_x, int spot_y, int cursor_line_h,
                                                        int popup_w, int popup_h,
                                                        int screen_w, int screen_h) noexcept {
    PopupGeometry g;
    g.width = std::max(1, popup_w);
    g.height = std::max(1, popup_h);

    constexpr int kMargin = 4;
    const int eff_line_h = std::max(0, cursor_line_h);

    int x = spot_x;
    if (screen_w > g.width + kMargin * 2) {
        x = std::clamp(x, kMargin, screen_w - g.width - kMargin);
    } else {
        x = std::max(0, screen_w - g.width);
    }

    int y = spot_y + eff_line_h + 4;
    // Flip popup ABOVE cursor line when bottom edge would overflow screen!
    if (screen_h > 0 && y + g.height > screen_h - kMargin) {
        const int above_y = spot_y - g.height - 4;
        if (above_y >= kMargin) {
            y = above_y;
            g.flipped_above_cursor = true;
        } else {
            y = std::max(0, screen_h - g.height - kMargin);
        }
    }
    if (y < kMargin && screen_h > g.height + kMargin * 2) {
        y = kMargin;
    }

    g.x = x;
    g.y = y;
    return g;
}

std::vector<std::uint8_t>
RenderedFrame::pack_zpixmap(const X11PixelFormatSpec& fmt) const {
    std::vector<std::uint8_t> out;
    if (width <= 0 || height <= 0 || argb_pixels.empty()) return out;

    const int bpp = (fmt.bits_per_pixel == 16 || fmt.bits_per_pixel == 24 || fmt.bits_per_pixel == 32)
                        ? fmt.bits_per_pixel
                        : 32;
    const int pad_bits = (fmt.scanline_pad == 8 || fmt.scanline_pad == 16 || fmt.scanline_pad == 32)
                             ? fmt.scanline_pad
                             : 32;
    const int pad_bytes = pad_bits / 8;
    const int raw_row_bytes = (width * bpp + 7) / 8;
    const int stride = ((raw_row_bytes + pad_bytes - 1) / pad_bytes) * pad_bytes;

    out.assign(static_cast<std::size_t>(stride * height), 0);

    for (int y = 0; y < height; ++y) {
        const auto* src = argb_pixels.data() + static_cast<std::size_t>(y * width);
        auto* dst = out.data() + static_cast<std::size_t>(y * stride);

        for (int x = 0; x < width; ++x) {
            const std::uint32_t argb = src[x];
            const std::uint32_t r8 = (argb >> 16) & 0xFFu;
            const std::uint32_t g8 = (argb >> 8) & 0xFFu;
            const std::uint32_t b8 = argb & 0xFFu;

            const std::uint32_t packed =
                scale_channel_to_mask(r8, fmt.red_mask) |
                scale_channel_to_mask(g8, fmt.green_mask) |
                scale_channel_to_mask(b8, fmt.blue_mask);

            if (bpp == 32) {
                if (!fmt.msb_first) {
                    dst[x * 4 + 0] = static_cast<std::uint8_t>(packed & 0xFFu);
                    dst[x * 4 + 1] = static_cast<std::uint8_t>((packed >> 8) & 0xFFu);
                    dst[x * 4 + 2] = static_cast<std::uint8_t>((packed >> 16) & 0xFFu);
                    dst[x * 4 + 3] = static_cast<std::uint8_t>((packed >> 24) & 0xFFu);
                } else {
                    dst[x * 4 + 0] = static_cast<std::uint8_t>((packed >> 24) & 0xFFu);
                    dst[x * 4 + 1] = static_cast<std::uint8_t>((packed >> 16) & 0xFFu);
                    dst[x * 4 + 2] = static_cast<std::uint8_t>((packed >> 8) & 0xFFu);
                    dst[x * 4 + 3] = static_cast<std::uint8_t>(packed & 0xFFu);
                }
            } else if (bpp == 24) {
                if (!fmt.msb_first) {
                    dst[x * 3 + 0] = static_cast<std::uint8_t>(packed & 0xFFu);
                    dst[x * 3 + 1] = static_cast<std::uint8_t>((packed >> 8) & 0xFFu);
                    dst[x * 3 + 2] = static_cast<std::uint8_t>((packed >> 16) & 0xFFu);
                } else {
                    dst[x * 3 + 0] = static_cast<std::uint8_t>((packed >> 16) & 0xFFu);
                    dst[x * 3 + 1] = static_cast<std::uint8_t>((packed >> 8) & 0xFFu);
                    dst[x * 3 + 2] = static_cast<std::uint8_t>(packed & 0xFFu);
                }
            } else if (bpp == 16) {
                if (!fmt.msb_first) {
                    dst[x * 2 + 0] = static_cast<std::uint8_t>(packed & 0xFFu);
                    dst[x * 2 + 1] = static_cast<std::uint8_t>((packed >> 8) & 0xFFu);
                } else {
                    dst[x * 2 + 0] = static_cast<std::uint8_t>((packed >> 8) & 0xFFu);
                    dst[x * 2 + 1] = static_cast<std::uint8_t>(packed & 0xFFu);
                }
            }
        }
    }
    return out;
}

} // namespace flypy
