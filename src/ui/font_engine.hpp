#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace flypy {

struct GlyphBitmap {
    int width = 0;
    int height = 0;
    int bearing_x = 0;     // Offset from pen_x to left of bitmap
    int bearing_y = 0;     // Offset from baseline_y upward to top of bitmap
    int advance_x = 0;     // Horizontal pen advance in pixels
    bool from_truetype = false;
    std::vector<std::uint8_t> alpha; // width * height 8-bit coverage (0..255)
};

class FontEngine {
public:
    FontEngine();
    ~FontEngine();

    FontEngine(const FontEngine&) = delete;
    FontEngine& operator=(const FontEngine&) = delete;

    // Loads embedded 16x16 FF16 monochrome fallback font pack
    [[nodiscard]] bool load_embedded_fallback(std::span<const std::byte> ff16_bytes);

    // Loads a TrueType (.ttf or .ttc with 'glyf' outlines; skips 'OTTO' CFF fonts)
    [[nodiscard]] bool load_truetype_file(const std::string& path);

    // Automatically searches custom_path, $FLYPY_FONT, user fonts, and CentOS 7 / Linux CJK fonts
    [[nodiscard]] bool auto_discover_truetype(std::string_view custom_path = {});

    void set_pixel_size(int px_height);
    [[nodiscard]] int pixel_size() const noexcept { return pixel_size_; }
    [[nodiscard]] int ascent_px() const noexcept;
    [[nodiscard]] int line_height_px() const noexcept;

    [[nodiscard]] bool has_truetype() const noexcept { return ttf_valid_; }
    [[nodiscard]] bool has_fallback() const noexcept { return !ff16_data_.empty(); }
    [[nodiscard]] const std::string& loaded_truetype_path() const noexcept { return ttf_path_; }

    // Renders a Unicode codepoint: uses TrueType vector outline if available & mapped (gid != 0),
    // otherwise falls back seamlessly per-codepoint to the embedded 16x16 Regular glyph pack.
    [[nodiscard]] const GlyphBitmap& render_codepoint(char32_t cp);

    [[nodiscard]] int measure_utf8_width(std::string_view text);

private:
    struct ContourPoint {
        float x = 0.0f;
        float y = 0.0f;
        bool on_curve = true;
    };

    struct LineSeg {
        float x0, y0, x1, y1;
    };

    void release_ttf_mmap() noexcept;
    [[nodiscard]] bool parse_sfnt_face(std::size_t face_offset);
    [[nodiscard]] std::uint32_t lookup_ttf_cmap(char32_t cp) const noexcept;
    [[nodiscard]] bool extract_glyph_segments(std::uint32_t glyph_id,
                                              float m00, float m01, float m10, float m11,
                                              float dx, float dy,
                                              int depth,
                                              std::vector<LineSeg>& out_segs) const;
    [[nodiscard]] bool rasterize_ttf_glyph(std::uint32_t glyph_id, GlyphBitmap& out) const;
    [[nodiscard]] bool rasterize_fallback_glyph(char32_t cp, GlyphBitmap& out) const;

    // Embedded FF16 fallback font state
    std::span<const std::byte> ff16_data_{};
    std::uint32_t ff16_count_ = 0;

    // Memory-mapped TrueType (.ttf / .ttc) state
    void* ttf_mmap_ = nullptr;
    std::size_t ttf_size_ = 0;
    std::span<const std::byte> ttf_bytes_{};
    std::string ttf_path_;
    bool ttf_valid_ = false;

    std::uint16_t units_per_em_ = 1000;
    std::int16_t ascender_ = 800;
    std::int16_t descender_ = -200;
    std::int16_t index_to_loc_fmt_ = 0;
    std::uint16_t num_glyphs_ = 0;
    std::uint16_t num_hmetrics_ = 0;

    std::uint32_t off_cmap_ = 0, len_cmap_ = 0;
    std::uint32_t off_hmtx_ = 0, len_hmtx_ = 0;
    std::uint32_t off_loca_ = 0, len_loca_ = 0;
    std::uint32_t off_glyf_ = 0, len_glyf_ = 0;
    std::uint32_t cmap_fmt12_off_ = 0;
    std::uint32_t cmap_fmt4_off_ = 0;

    int pixel_size_ = 18;
    std::unordered_map<std::uint64_t, GlyphBitmap> glyph_cache_;
};

} // namespace flypy
