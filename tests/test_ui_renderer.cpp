#include "test_framework.hpp"
#include "core/platform_nosudo.hpp"
#include "embedded_resources.hpp"
#include "ui/candidate_renderer.hpp"
#include "ui/font_engine.hpp"

#include <sys/stat.h>

using namespace flypy;

namespace {

int count_lit_pixels(const GlyphBitmap& g) {
    int lit = 0;
    for (std::uint8_t a : g.alpha) {
        if (a > 0) ++lit;
    }
    return lit;
}

} // namespace

FLYPY_TEST(UiRenderer, Embedded9800RegularGlyphs100PercentNonEmptyAndDetailed) {
    FontEngine fe;
    const auto ff = embedded::fallback_font_16_bytes();
    ASSERT_TRUE(fe.load_embedded_fallback(ff));
    fe.set_pixel_size(16);

    const std::uint32_t gcount = read_le<std::uint32_t>(ff.data() + 8);
    ASSERT_GE(gcount, 9500u);

    std::size_t empty_nonspace = 0;
    for (std::uint32_t i = 0; i < gcount; ++i) {
        const auto cp = static_cast<char32_t>(read_le<std::uint32_t>(ff.data() + 16 + i * 8));
        const GlyphBitmap& bmp = fe.render_codepoint(cp);
        if (cp == U' ') {
            EXPECT_EQ(count_lit_pixels(bmp), 0);
            EXPECT_EQ(bmp.advance_x, 8);
        } else if (count_lit_pixels(bmp) == 0) {
            ++empty_nonspace;
        }
    }
    EXPECT_EQ(empty_nonspace, 0u);

    // Verify Regular weight preserved internal strokes on complex characters (国, 鹤, 鿏, 𫫇)
    EXPECT_GE(count_lit_pixels(fe.render_codepoint(U'国')), 60);
    EXPECT_GE(count_lit_pixels(fe.render_codepoint(U'鹤')), 60);
    EXPECT_GE(count_lit_pixels(fe.render_codepoint(U'鿏')), 50);
    EXPECT_GE(count_lit_pixels(fe.render_codepoint(U'\U0002BAC7')), 50); // 𫫇
}

FLYPY_TEST(UiRenderer, TrueTypeNonZeroWindingCompositeAndPerCodepointFallback) {
    FontEngine fe;
    ASSERT_TRUE(fe.load_embedded_fallback(embedded::fallback_font_16_bytes()));
    fe.set_pixel_size(22);

    // 1. OTTO CFF2 font must be cleanly skipped (never misparsed as glyf!)
    const std::string noto_cff = "/usr/share/fonts/google-noto-sans-cjk-vf-fonts/NotoSansCJK-VF.ttc";
    struct stat st{};
    if (::stat(noto_cff.c_str(), &st) == 0) {
        EXPECT_FALSE(fe.load_truetype_file(noto_cff));
    }

    // 2. Host TrueType 'glyf' CJK font (DroidSansFallbackFull.ttf) test
    const std::string droid_ttf = "/usr/share/fonts/google-droid-sans-fonts/DroidSansFallbackFull.ttf";
    if (::stat(droid_ttf.c_str(), &st) == 0) {
        ASSERT_TRUE(fe.load_truetype_file(droid_ttf));
        EXPECT_TRUE(fe.has_truetype());

        // Space U+0020 (loca[g] == loca[g+1]) must succeed with 0 pixels & positive advance
        const GlyphBitmap& sp = fe.render_codepoint(U' ');
        EXPECT_EQ(count_lit_pixels(sp), 0);
        EXPECT_GT(sp.advance_x, 3);

        // Simple & composite CJK glyphs must render via TrueType with Non-Zero Winding (no center hole on '十')
        const GlyphBitmap& cross = fe.render_codepoint(U'十');
        EXPECT_TRUE(cross.from_truetype);
        ASSERT_GT(cross.width, 6);
        ASSERT_GT(cross.height, 6);
        // Check neighborhood around center of '十' has solid ink (Non-Zero Winding prevents stroke-crossing hole!)
        int center_ink = 0;
        for (int dy = -1; dy <= 1; ++dy) {
            for (int dx = -1; dx <= 1; ++dx) {
                const int cx = cross.width / 2 + dx;
                const int cy = cross.height / 2 + dy;
                center_ink += cross.alpha[static_cast<std::size_t>(cy * cross.width + cx)];
            }
        }
        EXPECT_GT(center_ink, 200);

        for (char32_t cp : {U'国', U'鹤', U'赢', U'双', U'拼'}) {
            const GlyphBitmap& g = fe.render_codepoint(cp);
            EXPECT_TRUE(g.from_truetype);
            EXPECT_GT(count_lit_pixels(g), 60);
        }

        // Unmapped codepoints in DroidSansFallbackFull (U+9FCF 鿏 & Plane-2 U+2BAC7 𫫇 -> glyph_id == 0)
        // MUST seamlessly fall back per-codepoint to embedded 16x16 bitmap pack!
        const GlyphBitmap& fb1 = fe.render_codepoint(U'\u9FCF');     // 鿏
        EXPECT_FALSE(fb1.from_truetype);
        EXPECT_GT(count_lit_pixels(fb1), 40);

        const GlyphBitmap& fb2 = fe.render_codepoint(U'\U0002BAC7'); // 𫫇
        EXPECT_FALSE(fb2.from_truetype);
        EXPECT_GT(count_lit_pixels(fb2), 40);
    }
}

FLYPY_TEST(UiRenderer, PopupGeometryFlipAndMultiDepthPixelPacking) {
    FontEngine fe;
    ASSERT_TRUE(fe.load_embedded_fallback(embedded::fallback_font_16_bytes()));
    CandidateRenderer renderer(fe);

    PreeditView pv;
    pv.visible = true;
    pv.chinese_mode = true;
    pv.selected_prefix = "小鹤";
    pv.segmented_code = "ul'pb";
    pv.page_index = 0;
    pv.total_pages = 3;
    pv.page_candidates = {
        {1, "双拼", true, false},
        {2, "水平", false, false},
        {3, "商品", false, false},
    };

    const RenderedFrame frame = renderer.render(pv, /*dark_theme=*/true);
    ASSERT_GT(frame.width, 120);
    ASSERT_GT(frame.height, 36);
    ASSERT_EQ(frame.argb_pixels.size(), static_cast<std::size_t>(frame.width * frame.height));

    // Normal mid-screen placement: below cursor
    const auto g_mid = CandidateRenderer::compute_popup_geometry(200, 300, 20, frame.width, frame.height, 1920, 1080);
    EXPECT_FALSE(g_mid.flipped_above_cursor);
    EXPECT_EQ(g_mid.y, 324);

    // Near bottom-right corner: clamps X inside screen AND flips Y above cursor!
    const auto g_bot = CandidateRenderer::compute_popup_geometry(1850, 1055, 20, frame.width, frame.height, 1920, 1080);
    EXPECT_TRUE(g_bot.flipped_above_cursor);
    EXPECT_LE(g_bot.x + g_bot.width, 1916);
    EXPECT_LT(g_bot.y + g_bot.height, 1055);

    // Verify 32bpp, 24bpp, and 16bpp RGB565 (CentOS 7 VNC) ZPixmap packers
    const auto z32 = frame.pack_zpixmap(X11PixelFormatSpec{
        .bits_per_pixel = 32, .scanline_pad = 32, .msb_first = false,
        .red_mask = 0xFF0000u, .green_mask = 0x00FF00u, .blue_mask = 0x0000FFu});
    EXPECT_EQ(z32.size(), static_cast<std::size_t>(frame.width * frame.height * 4));

    const auto z16 = frame.pack_zpixmap(X11PixelFormatSpec{
        .bits_per_pixel = 16, .scanline_pad = 32, .msb_first = false,
        .red_mask = 0xF800u, .green_mask = 0x07E0u, .blue_mask = 0x001Fu});
    const int expected_16_stride = ((frame.width * 2 + 3) / 4) * 4;
    EXPECT_EQ(z16.size(), static_cast<std::size_t>(expected_16_stride * frame.height));
}
