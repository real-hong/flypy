#include "test_framework.hpp"
#include "core/platform_nosudo.hpp"
#include "embedded_resources.hpp"
#include "ui/candidate_renderer.hpp"
#include "ui/font_engine.hpp"

#include <fstream>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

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

    // 2. Host TrueType 'glyf' CJK font (DroidSansFallbackFull.ttf or auto-discovered CentOS 7 wqy-microhei.ttc)
    const std::string droid_ttf = "/usr/share/fonts/google-droid-sans-fonts/DroidSansFallbackFull.ttf";
    const bool loaded_host_ttf =
        (::stat(droid_ttf.c_str(), &st) == 0 && fe.load_truetype_file(droid_ttf)) ||
        fe.auto_discover_truetype();
    if (loaded_host_ttf) {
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

        // Plane-2 ExtB U+2BAC7 𫫇 renders non-empty (either TrueType or seamless FF16 fallback)
        const GlyphBitmap& fb2 = fe.render_codepoint(U'\U0002BAC7'); // 𫫇
        if (::stat(droid_ttf.c_str(), &st) == 0 && fe.loaded_truetype_path() == droid_ttf) {
            EXPECT_FALSE(fb2.from_truetype);
        }
        EXPECT_GT(count_lit_pixels(fb2), 40);
    }

    // 3. Exotic unmapped codepoint U+10FFFF synthesizes hollow fallback box (never crashes or returns 0-width)
    const GlyphBitmap& box = fe.render_codepoint(U'\U0010FFFF');
    EXPECT_GT(box.advance_x, 4);
    EXPECT_GT(count_lit_pixels(box), 10);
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

namespace {

void put_be16(std::vector<std::uint8_t>& b, std::uint16_t v) {
    std::uint8_t tmp[2];
    write_be<std::uint16_t>(tmp, v);
    b.insert(b.end(), tmp, tmp + 2);
}

void put_be32(std::vector<std::uint8_t>& b, std::uint32_t v) {
    std::uint8_t tmp[4];
    write_be<std::uint32_t>(tmp, v);
    b.insert(b.end(), tmp, tmp + 4);
}

// Builds a minimal valid 2-glyph ('A' = gid 1 rectangle) SFNT TrueType buffer with customizable cmap sub_rel
std::vector<std::uint8_t> build_synthetic_ttf(std::uint32_t cmap_sub_rel_override = 12u) {
    // 7 tables: head(54), hhea(36), maxp(6), hmtx(8), loca(6), glyf(34), cmap(40)
    // Header = 12 + 7 * 16 = 124 bytes
    constexpr std::uint32_t off_head = 124;
    constexpr std::uint32_t off_hhea = off_head + 56;
    constexpr std::uint32_t off_maxp = off_hhea + 36;
    constexpr std::uint32_t off_hmtx = off_maxp + 8;
    constexpr std::uint32_t off_loca = off_hmtx + 8;
    constexpr std::uint32_t off_glyf = off_loca + 8;
    constexpr std::uint32_t off_cmap = off_glyf + 36;
    constexpr std::uint32_t total_sz = off_cmap + 40;

    std::vector<std::uint8_t> f(total_sz, 0);
    write_be<std::uint32_t>(f.data() + 0, 0x00010000u);
    write_be<std::uint16_t>(f.data() + 4, 7u);

    auto set_rec = [&](std::size_t idx, std::uint32_t tag, std::uint32_t off, std::uint32_t len) {
        std::uint8_t* r = f.data() + 12 + idx * 16;
        write_be<std::uint32_t>(r + 0, tag);
        write_be<std::uint32_t>(r + 8, off);
        write_be<std::uint32_t>(r + 12, len);
    };
    set_rec(0, 0x68656164u, off_head, 54); // head
    set_rec(1, 0x68686561u, off_hhea, 36); // hhea
    set_rec(2, 0x6D617870u, off_maxp, 6);  // maxp
    set_rec(3, 0x686D7478u, off_hmtx, 8);  // hmtx
    set_rec(4, 0x6C6F6361u, off_loca, 6);  // loca
    set_rec(5, 0x676C7966u, off_glyf, 34); // glyf
    set_rec(6, 0x636D6170u, off_cmap, 40); // cmap

    // head: unitsPerEm=1000, indexToLocFormat=0
    write_be<std::uint16_t>(f.data() + off_head + 18, 1000u);
    write_be<std::int16_t>(f.data() + off_head + 50, 0);
    // hhea: ascender=800, descender=-200, numberOfHMetrics=2
    write_be<std::int16_t>(f.data() + off_hhea + 4, 800);
    write_be<std::int16_t>(f.data() + off_hhea + 6, -200);
    write_be<std::uint16_t>(f.data() + off_hhea + 34, 2u);
    // maxp: numGlyphs=2
    write_be<std::uint16_t>(f.data() + off_maxp + 4, 2u);
    // hmtx: gid0 adv=500, gid1 adv=600
    write_be<std::uint16_t>(f.data() + off_hmtx + 0, 500u);
    write_be<std::uint16_t>(f.data() + off_hmtx + 4, 600u);
    // loca (short format / 2): [0, 0, 17] -> gid0 empty, gid1 0..34
    write_be<std::uint16_t>(f.data() + off_loca + 0, 0u);
    write_be<std::uint16_t>(f.data() + off_loca + 2, 0u);
    write_be<std::uint16_t>(f.data() + off_loca + 4, 17u);

    // glyf gid1: 1-contour 4-point solid rectangle (50,0)->(550,0)->(550,700)->(50,700)
    std::uint8_t* g = f.data() + off_glyf;
    write_be<std::int16_t>(g + 0, 1);
    write_be<std::int16_t>(g + 2, 50);
    write_be<std::int16_t>(g + 4, 0);
    write_be<std::int16_t>(g + 6, 550);
    write_be<std::int16_t>(g + 8, 700);
    write_be<std::uint16_t>(g + 10, 3u); // endPt = 3 (4 pts)
    write_be<std::uint16_t>(g + 12, 0u); // 0 instructions
    g[14] = 1; g[15] = 1; g[16] = 1; g[17] = 1; // ON_CURVE, 16-bit deltas
    write_be<std::int16_t>(g + 18, 50);
    write_be<std::int16_t>(g + 20, 500);
    write_be<std::int16_t>(g + 22, 0);
    write_be<std::int16_t>(g + 24, -500);
    write_be<std::int16_t>(g + 26, 0);
    write_be<std::int16_t>(g + 28, 0);
    write_be<std::int16_t>(g + 30, 700);
    write_be<std::int16_t>(g + 32, 0);

    // cmap: 1 encoding record -> Format 12 mapping 'A' (0x41) -> gid 1
    std::uint8_t* c = f.data() + off_cmap;
    write_be<std::uint16_t>(c + 0, 0u);
    write_be<std::uint16_t>(c + 2, 1u);
    write_be<std::uint16_t>(c + 4, 0u); // plat = 0 (Unicode)
    write_be<std::uint16_t>(c + 6, 4u);
    write_be<std::uint32_t>(c + 8, cmap_sub_rel_override);
    write_be<std::uint16_t>(c + 12, 12u); // format 12
    write_be<std::uint32_t>(c + 16, 28u); // length
    write_be<std::uint32_t>(c + 24, 1u);  // numGroups = 1
    write_be<std::uint32_t>(c + 28, 0x41u);
    write_be<std::uint32_t>(c + 32, 0x41u);
    write_be<std::uint32_t>(c + 36, 1u);
    return f;
}

} // namespace

FLYPY_TEST(UiRenderer, MalformedFontSafetyMultiFaceTtcAndExactMultiDepthPixelValues) {
    FontEngine fe;

    // 1. FF16 fallback negative validation
    const std::array<std::byte, 8> tiny{};
    EXPECT_FALSE(fe.load_embedded_fallback(tiny));
    std::vector<std::byte> bad_ff(64, std::byte{0});
    EXPECT_FALSE(fe.load_embedded_fallback(bad_ff));
    bad_ff[0] = std::byte{'F'}; bad_ff[1] = std::byte{'F'}; bad_ff[2] = std::byte{'1'}; bad_ff[3] = std::byte{'6'};
    write_le<std::uint32_t>(bad_ff.data() + 4, 1u);
    write_le<std::uint32_t>(bad_ff.data() + 8, 100u); // Claims 100 glyphs in 64B buffer -> must reject!
    EXPECT_FALSE(fe.load_embedded_fallback(bad_ff));

    ASSERT_TRUE(fe.load_embedded_fallback(embedded::fallback_font_16_bytes()));

    const std::string ttf_path = "/tmp/flypy_synth_" + std::to_string(static_cast<long>(::getpid())) + ".ttf";

    // 2. Valid synthetic .ttf loads and rasterizes solid 'A' via TrueType
    {
        const auto good = build_synthetic_ttf(12u);
        std::ofstream ofs(ttf_path, std::ios::binary | std::ios::trunc);
        ofs.write(reinterpret_cast<const char*>(good.data()), static_cast<std::streamsize>(good.size()));
    }
    ASSERT_TRUE(fe.load_truetype_file(ttf_path));
    const GlyphBitmap& ga = fe.render_codepoint(U'A');
    EXPECT_TRUE(ga.from_truetype);
    EXPECT_GT(count_lit_pixels(ga), 30);

    // 3. Regression for H5: 32-bit wraparound `sub_rel = 0xFFFFFFF8u` in cmap MUST NOT read OOB / SIGSEGV!
    {
        const auto wrap_ttf = build_synthetic_ttf(0xFFFFFFF8u);
        std::ofstream ofs(ttf_path, std::ios::binary | std::ios::trunc);
        ofs.write(reinterpret_cast<const char*>(wrap_ttf.data()), static_cast<std::streamsize>(wrap_ttf.size()));
    }
    EXPECT_FALSE(fe.load_truetype_file(ttf_path));

    // 4. Regression for H6: 2-face .ttc where Face 0 is valid ('A', no '中') and Face 1 fails mid-parse (bad loca len)
    //    Face 1's partial failure MUST NOT overwrite Face 0's validated loca/cmap offsets!
    {
        std::vector<std::uint8_t> ttc;
        // 'ttcf' header: tag(4) + ver(4) + num_faces=2(4) + off0=20(4) + off1(4) = 20 bytes
        put_be32(ttc, 0x74746366u);
        put_be32(ttc, 0x00010000u);
        put_be32(ttc, 2u);

        const auto face0 = build_synthetic_ttf(12u);
        const std::uint32_t f0_off = 20u;
        const std::uint32_t f1_off = f0_off + static_cast<std::uint32_t>(face0.size());
        put_be32(ttc, f0_off);
        put_be32(ttc, f1_off);

        ttc.insert(ttc.end(), face0.begin(), face0.end());
        // Shift Face 0's table directory offsets by +20 bytes (since TTC table offsets are relative to file byte 0)
        for (std::size_t i = 0; i < 7; ++i) {
            std::uint8_t* rec = ttc.data() + f0_off + 12 + i * 16;
            const std::uint32_t old_off = read_be<std::uint32_t>(rec + 8);
            write_be<std::uint32_t>(rec + 8, old_off + f0_off);
        }

        // Append Face 1 directory with num_glyphs=2 (from shared maxp) but corrupt loca length = 2 (< req_loca = 6)!
        auto face1_dir = std::vector<std::uint8_t>(ttc.begin() + f0_off, ttc.begin() + f0_off + 124);
        write_be<std::uint32_t>(face1_dir.data() + 12 + 4 * 16 + 8, 0u);  // off_loca = 0
        write_be<std::uint32_t>(face1_dir.data() + 12 + 4 * 16 + 12, 2u); // len_loca = 2 -> fails mid-parse!
        ttc.insert(ttc.end(), face1_dir.begin(), face1_dir.end());

        std::ofstream ofs(ttf_path, std::ios::binary | std::ios::trunc);
        ofs.write(reinterpret_cast<const char*>(ttc.data()), static_cast<std::streamsize>(ttc.size()));
    }
    ASSERT_TRUE(fe.load_truetype_file(ttf_path));
    const GlyphBitmap& ga_ttc = fe.render_codepoint(U'A');
    EXPECT_TRUE(ga_ttc.from_truetype);
    EXPECT_GT(count_lit_pixels(ga_ttc), 30);
    ::unlink(ttf_path.c_str());

    // 5. Exact pixel byte verification across 32bpp, 24bpp, and 16bpp (LSBFirst & MSBFirst + scanline_pad + Light Theme)
    RenderedFrame rf;
    rf.width = 3;
    rf.height = 1;
    rf.argb_pixels = {0xFFFF0000u /* Red */, 0xFF00FF00u /* Green */, 0xFF0000FFu /* Blue */};

    // 32bpp BGRX LSBFirst vs MSBFirst
    const auto p32_le = rf.pack_zpixmap(X11PixelFormatSpec{
        .bits_per_pixel = 32, .scanline_pad = 32, .msb_first = false,
        .red_mask = 0xFF0000u, .green_mask = 0x00FF00u, .blue_mask = 0x0000FFu});
    ASSERT_EQ(p32_le.size(), 12u);
    EXPECT_EQ(p32_le[0], 0x00u); EXPECT_EQ(p32_le[1], 0x00u); EXPECT_EQ(p32_le[2], 0xFFu); EXPECT_EQ(p32_le[3], 0x00u);
    EXPECT_EQ(p32_le[4], 0x00u); EXPECT_EQ(p32_le[5], 0xFFu); EXPECT_EQ(p32_le[6], 0x00u);
    EXPECT_EQ(p32_le[8], 0xFFu); EXPECT_EQ(p32_le[9], 0x00u); EXPECT_EQ(p32_le[10], 0x00u);

    const auto p32_be = rf.pack_zpixmap(X11PixelFormatSpec{
        .bits_per_pixel = 32, .scanline_pad = 32, .msb_first = true,
        .red_mask = 0xFF0000u, .green_mask = 0x00FF00u, .blue_mask = 0x0000FFu});
    ASSERT_EQ(p32_be.size(), 12u);
    EXPECT_EQ(p32_be[0], 0x00u); EXPECT_EQ(p32_be[1], 0xFFu); EXPECT_EQ(p32_be[2], 0x00u); EXPECT_EQ(p32_be[3], 0x00u);

    // 24bpp BGR LSBFirst & MSBFirst with scanline_pad = 32 (3*3=9 -> padded to 12) and scanline_pad = 8 (9 bytes)
    const auto p24_le = rf.pack_zpixmap(X11PixelFormatSpec{
        .bits_per_pixel = 24, .scanline_pad = 32, .msb_first = false,
        .red_mask = 0xFF0000u, .green_mask = 0x00FF00u, .blue_mask = 0x0000FFu});
    ASSERT_EQ(p24_le.size(), 12u);
    EXPECT_EQ(p24_le[0], 0x00u); EXPECT_EQ(p24_le[1], 0x00u); EXPECT_EQ(p24_le[2], 0xFFu);
    EXPECT_EQ(p24_le[3], 0x00u); EXPECT_EQ(p24_le[4], 0xFFu); EXPECT_EQ(p24_le[5], 0x00u);
    EXPECT_EQ(p24_le[6], 0xFFu); EXPECT_EQ(p24_le[7], 0x00u); EXPECT_EQ(p24_le[8], 0x00u);

    const auto p24_be_pad8 = rf.pack_zpixmap(X11PixelFormatSpec{
        .bits_per_pixel = 24, .scanline_pad = 8, .msb_first = true,
        .red_mask = 0xFF0000u, .green_mask = 0x00FF00u, .blue_mask = 0x0000FFu});
    ASSERT_EQ(p24_be_pad8.size(), 9u);
    EXPECT_EQ(p24_be_pad8[0], 0xFFu); EXPECT_EQ(p24_be_pad8[1], 0x00u); EXPECT_EQ(p24_be_pad8[2], 0x00u);

    // 16bpp RGB565 LSBFirst & MSBFirst (3*2=6 -> padded to 8 under scanline_pad = 32)
    const auto p16_le = rf.pack_zpixmap(X11PixelFormatSpec{
        .bits_per_pixel = 16, .scanline_pad = 32, .msb_first = false,
        .red_mask = 0xF800u, .green_mask = 0x07E0u, .blue_mask = 0x001Fu});
    ASSERT_EQ(p16_le.size(), 8u);
    EXPECT_EQ(read_le<std::uint16_t>(p16_le.data() + 0), 0xF800u);
    EXPECT_EQ(read_le<std::uint16_t>(p16_le.data() + 2), 0x07E0u);
    EXPECT_EQ(read_le<std::uint16_t>(p16_le.data() + 4), 0x001Fu);

    const auto p16_be = rf.pack_zpixmap(X11PixelFormatSpec{
        .bits_per_pixel = 16, .scanline_pad = 16, .msb_first = true,
        .red_mask = 0xF800u, .green_mask = 0x07E0u, .blue_mask = 0x001Fu});
    ASSERT_EQ(p16_be.size(), 6u);
    EXPECT_EQ(read_be<std::uint16_t>(p16_be.data() + 0), 0xF800u);

    // Light theme & invisible preedit & tiny screen clamping
    CandidateRenderer renderer(fe);
    PreeditView invisible_pv;
    invisible_pv.visible = false;
    EXPECT_EQ(renderer.render(invisible_pv).width, 0);

    PreeditView light_pv;
    light_pv.visible = true;
    light_pv.segmented_code = "xn";
    light_pv.page_candidates = {{1, "小", true, true}};
    const auto light_frame = renderer.render(light_pv, /*dark_theme=*/false);
    EXPECT_GT(light_frame.width, 40);
    const auto tiny_g = CandidateRenderer::compute_popup_geometry(-20, -10, 18, 200, 60, 100, 40);
    EXPECT_GE(tiny_g.x, 0);
    EXPECT_GE(tiny_g.y, 0);
    (void)put_be16;
}
