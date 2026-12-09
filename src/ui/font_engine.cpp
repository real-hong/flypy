#include "ui/font_engine.hpp"
#include "core/platform_nosudo.hpp"
#include "core/utf8.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <dirent.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

namespace flypy {

FontEngine::FontEngine() = default;

FontEngine::~FontEngine() {
    release_ttf_mmap();
}

void FontEngine::release_ttf_mmap() noexcept {
    if (ttf_mmap_ != nullptr && ttf_size_ > 0) {
        ::munmap(ttf_mmap_, ttf_size_);
    }
    ttf_mmap_ = nullptr;
    ttf_size_ = 0;
    ttf_bytes_ = {};
    ttf_valid_ = false;
    ttf_path_.clear();
}

void FontEngine::set_pixel_size(int px_height) {
    const int clamped = std::clamp(px_height, 14, 48);
    if (clamped != pixel_size_) {
        pixel_size_ = clamped;
        glyph_cache_.clear();
    }
}

int FontEngine::ascent_px() const noexcept {
    if (ttf_valid_ && units_per_em_ > 0) {
        const float scale = static_cast<float>(pixel_size_) / static_cast<float>(units_per_em_);
        return std::max(12, static_cast<int>(std::lround(static_cast<float>(ascender_) * scale)));
    }
    const int scale_mult = (pixel_size_ >= 28) ? 2 : 1;
    return 14 * scale_mult;
}

int FontEngine::line_height_px() const noexcept {
    if (ttf_valid_ && units_per_em_ > 0) {
        const float scale = static_cast<float>(pixel_size_) / static_cast<float>(units_per_em_);
        const int h = static_cast<int>(std::lround(static_cast<float>(ascender_ - descender_) * scale));
        return std::max(pixel_size_ + 2, h + 2);
    }
    const int scale_mult = (pixel_size_ >= 28) ? 2 : 1;
    return std::max(pixel_size_, 16 * scale_mult) + 2;
}

bool FontEngine::load_embedded_fallback(std::span<const std::byte> ff16_bytes) {
    if (ff16_bytes.size() < 16) return false;
    if (ff16_bytes[0] != std::byte{'F'} || ff16_bytes[1] != std::byte{'F'} ||
        ff16_bytes[2] != std::byte{'1'} || ff16_bytes[3] != std::byte{'6'}) {
        return false;
    }
    const std::uint32_t ver = read_le<std::uint32_t>(ff16_bytes.data() + 4);
    const std::uint32_t cnt = read_le<std::uint32_t>(ff16_bytes.data() + 8);
    if (ver != 1) return false;
    const std::uint64_t expected_sz = 16ULL + static_cast<std::uint64_t>(cnt) * (8ULL + 32ULL);
    if (ff16_bytes.size() < expected_sz) return false;

    ff16_data_ = ff16_bytes;
    ff16_count_ = cnt;
    glyph_cache_.clear();
    return true;
}

bool FontEngine::parse_sfnt_face(std::size_t face_offset) {
    if (face_offset > ttf_bytes_.size() || ttf_bytes_.size() - face_offset < 12) return false;
    const auto* base = ttf_bytes_.data() + face_offset;
    const std::uint32_t sfnt = read_be<std::uint32_t>(base);
    // Accept TrueType 0x00010000 or 'true' (0x74727565); explicitly skip 'OTTO' CFF/CFF2!
    if (sfnt != 0x00010000u && sfnt != 0x74727565u) {
        return false;
    }

    const std::uint16_t num_tables = read_be<std::uint16_t>(base + 4);
    if (static_cast<std::uint64_t>(face_offset) + 12ULL + static_cast<std::uint64_t>(num_tables) * 16ULL >
        ttf_bytes_.size()) {
        return false;
    }

    std::uint32_t off_head = 0, len_head = 0;
    std::uint32_t off_hhea = 0, len_hhea = 0;
    std::uint32_t off_maxp = 0, len_maxp = 0;
    std::uint32_t loc_off_cmap = 0, loc_len_cmap = 0;
    std::uint32_t loc_off_hmtx = 0, loc_len_hmtx = 0;
    std::uint32_t loc_off_loca = 0, loc_len_loca = 0;
    std::uint32_t loc_off_glyf = 0, loc_len_glyf = 0;

    // Note: In both .ttf and .ttc, TableRecord offsets are ALWAYS relative to file byte 0!
    for (std::uint16_t i = 0; i < num_tables; ++i) {
        const auto* rec = base + 12 + static_cast<std::size_t>(i) * 16;
        const std::uint32_t tag = read_be<std::uint32_t>(rec);
        const std::uint32_t off = read_be<std::uint32_t>(rec + 8);
        const std::uint32_t len = read_be<std::uint32_t>(rec + 12);
        if (static_cast<std::uint64_t>(off) + len > ttf_bytes_.size()) {
            return false;
        }
        switch (tag) {
            case 0x68656164u: off_head = off; len_head = len; break; // 'head'
            case 0x68686561u: off_hhea = off; len_hhea = len; break; // 'hhea'
            case 0x6D617870u: off_maxp = off; len_maxp = len; break; // 'maxp'
            case 0x636D6170u: loc_off_cmap = off; loc_len_cmap = len; break; // 'cmap'
            case 0x686D7478u: loc_off_hmtx = off; loc_len_hmtx = len; break; // 'hmtx'
            case 0x6C6F6361u: loc_off_loca = off; loc_len_loca = len; break; // 'loca'
            case 0x676C7966u: loc_off_glyf = off; loc_len_glyf = len; break; // 'glyf'
            default: break;
        }
    }

    if (len_head < 54 || len_hhea < 36 || len_maxp < 6 ||
        loc_len_cmap < 4 || loc_len_hmtx < 4 || loc_len_loca < 2 || loc_len_glyf == 0) {
        return false;
    }

    const std::uint16_t loc_units_per_em = read_be<std::uint16_t>(ttf_bytes_.data() + off_head + 18);
    const std::int16_t loc_index_to_loc_fmt = read_be<std::int16_t>(ttf_bytes_.data() + off_head + 50);
    if (loc_units_per_em < 16 || (loc_index_to_loc_fmt != 0 && loc_index_to_loc_fmt != 1)) {
        return false;
    }

    const std::int16_t loc_ascender = read_be<std::int16_t>(ttf_bytes_.data() + off_hhea + 4);
    const std::int16_t loc_descender = read_be<std::int16_t>(ttf_bytes_.data() + off_hhea + 6);
    const std::uint16_t loc_num_hmetrics = read_be<std::uint16_t>(ttf_bytes_.data() + off_hhea + 34);
    const std::uint16_t loc_num_glyphs = read_be<std::uint16_t>(ttf_bytes_.data() + off_maxp + 4);
    if (loc_num_glyphs == 0 || loc_num_hmetrics == 0) {
        return false;
    }

    const std::size_t req_loca =
        (static_cast<std::size_t>(loc_num_glyphs) + 1) * (loc_index_to_loc_fmt == 0 ? 2u : 4u);
    if (loc_len_loca < req_loca) {
        return false;
    }

    // Locate cmap Format 12 (32-bit Unicode) and Format 4 (BMP Unicode) subtables using 64-bit bounds arithmetic
    std::uint32_t loc_cmap_fmt12_off = 0;
    std::uint32_t loc_cmap_fmt4_off = 0;
    const auto* cmap_base = ttf_bytes_.data() + loc_off_cmap;
    const std::uint16_t cmap_num = read_be<std::uint16_t>(cmap_base + 2);
    if (4ULL + static_cast<std::uint64_t>(cmap_num) * 8ULL > loc_len_cmap) {
        return false;
    }

    for (std::uint16_t i = 0; i < cmap_num; ++i) {
        const auto* er = cmap_base + 4 + static_cast<std::size_t>(i) * 8;
        const std::uint16_t plat = read_be<std::uint16_t>(er);
        const std::uint16_t enc = read_be<std::uint16_t>(er + 2);
        const std::uint32_t sub_rel = read_be<std::uint32_t>(er + 4);
        if (static_cast<std::uint64_t>(sub_rel) + 8ULL > loc_len_cmap) continue;

        const bool is_unicode = (plat == 0) || (plat == 3 && (enc == 1 || enc == 10));
        if (!is_unicode) continue;

        const std::uint64_t sub_abs64 = static_cast<std::uint64_t>(loc_off_cmap) + sub_rel;
        if (sub_abs64 + 16ULL > ttf_bytes_.size() || sub_abs64 > 0xFFFFFFFFULL) continue;
        const auto sub_abs = static_cast<std::uint32_t>(sub_abs64);

        const std::uint16_t fmt = read_be<std::uint16_t>(ttf_bytes_.data() + sub_abs);
        if (fmt == 12 && static_cast<std::uint64_t>(sub_rel) + 16ULL <= loc_len_cmap) {
            loc_cmap_fmt12_off = sub_abs;
        } else if (fmt == 4 && static_cast<std::uint64_t>(sub_rel) + 14ULL <= loc_len_cmap &&
                   loc_cmap_fmt4_off == 0) {
            loc_cmap_fmt4_off = sub_abs;
        }
    }

    if (loc_cmap_fmt12_off == 0 && loc_cmap_fmt4_off == 0) {
        return false;
    }

    // Commit validated face atomically so a failed subsequent .ttc face never corrupts an earlier valid face
    units_per_em_ = loc_units_per_em;
    ascender_ = loc_ascender;
    descender_ = loc_descender;
    index_to_loc_fmt_ = loc_index_to_loc_fmt;
    num_glyphs_ = loc_num_glyphs;
    num_hmetrics_ = loc_num_hmetrics;
    off_cmap_ = loc_off_cmap;
    len_cmap_ = loc_len_cmap;
    off_hmtx_ = loc_off_hmtx;
    len_hmtx_ = loc_len_hmtx;
    off_loca_ = loc_off_loca;
    len_loca_ = loc_len_loca;
    off_glyf_ = loc_off_glyf;
    len_glyf_ = loc_len_glyf;
    cmap_fmt12_off_ = loc_cmap_fmt12_off;
    cmap_fmt4_off_ = loc_cmap_fmt4_off;
    return true;
}

bool FontEngine::load_truetype_file(const std::string& path) {
    release_ttf_mmap();
    glyph_cache_.clear();

    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    struct stat st{};
    if (::fstat(fd, &st) != 0 || st.st_size < 64) {
        ::close(fd);
        return false;
    }
    const auto sz = static_cast<std::size_t>(st.st_size);
    void* addr = ::mmap(nullptr, sz, PROT_READ, MAP_PRIVATE, fd, 0);
    ::close(fd);
    if (addr == MAP_FAILED) return false;

    ttf_mmap_ = addr;
    ttf_size_ = sz;
    ttf_bytes_ = std::span<const std::byte>(static_cast<const std::byte*>(addr), sz);

    const std::uint32_t tag = read_be<std::uint32_t>(ttf_bytes_.data());
    bool ok = false;
    if (tag == 0x74746366u) { // 'ttcf' TrueType Collection
        if (sz >= 16) {
            const std::uint32_t num_faces = read_be<std::uint32_t>(ttf_bytes_.data() + 8);
            const std::uint32_t max_check = std::min<std::uint32_t>(num_faces, 16);
            if (12 + static_cast<std::size_t>(max_check) * 4 <= sz) {
                for (std::uint32_t f = 0; f < max_check; ++f) {
                    const std::uint32_t f_off = read_be<std::uint32_t>(ttf_bytes_.data() + 12 + f * 4);
                    if (parse_sfnt_face(f_off)) {
                        ttf_valid_ = true;
                        // Prefer a face that actually covers CJK Unified Ideograph '中' (U+4E2D)
                        if (lookup_ttf_cmap(U'\u4E2D') != 0) {
                            ok = true;
                            break;
                        }
                        ok = true;
                    }
                }
            }
        }
    } else {
        ok = parse_sfnt_face(0);
    }

    if (!ok) {
        release_ttf_mmap();
        return false;
    }

    ttf_valid_ = true;
    ttf_path_ = path;
    return true;
}

bool FontEngine::auto_discover_truetype(std::string_view custom_path) {
    auto try_cjk_ttf = [&](const std::string& p) -> bool {
        if (p.empty()) return false;
        if (!load_truetype_file(p)) return false;
        if (lookup_ttf_cmap(U'\u4E2D') != 0) return true;
        release_ttf_mmap();
        return false;
    };

    if (!custom_path.empty() && try_cjk_ttf(std::string(custom_path))) {
        return true;
    }
    if (const char* env_f = std::getenv("FLYPY_FONT"); env_f != nullptr && env_f[0] != '\0') {
        if (try_cjk_ttf(env_f)) return true;
    }

    // Known CentOS 7 / RHEL / Fedora / Debian TrueType ('glyf') CJK font locations
    const std::array<std::string_view, 8> known_paths = {
        "/usr/share/fonts/wqy-microhei/wqy-microhei.ttc",
        "/usr/share/fonts/wqy-zenhei/wqy-zenhei.ttc",
        "/usr/share/fonts/google-droid/DroidSansFallback.ttf",
        "/usr/share/fonts/google-droid-sans-fonts/DroidSansFallbackFull.ttf",
        "/usr/share/fonts/cjkuni-uming/uming.ttc",
        "/usr/share/fonts/cjkuni-ukai/ukai.ttc",
        "/usr/share/fonts/truetype/wqy/wqy-microhei.ttc",
        "/usr/share/fonts/truetype/droid/DroidSansFallbackFull.ttf",
    };
    for (std::string_view kp : known_paths) {
        if (try_cjk_ttf(std::string(kp))) return true;
    }

    // Scan user font dirs & /usr/share/fonts (depth <= 2) without std::filesystem statx overhead
    const std::string home = get_home_dir();
    const std::array<std::string, 3> scan_roots = {
        home + "/.local/share/fonts",
        home + "/.fonts",
        "/usr/share/fonts",
    };

    auto has_ttf_ext = [](std::string_view name) noexcept {
        return name.ends_with(".ttf") || name.ends_with(".ttc") ||
               name.ends_with(".TTF") || name.ends_with(".TTC");
    };

    for (const std::string& root : scan_roots) {
        DIR* d1 = ::opendir(root.c_str());
        if (!d1) continue;
        while (const dirent* e1 = ::readdir(d1)) {
            if (e1->d_name[0] == '.') continue;
            const std::string p1 = root + "/" + e1->d_name;
            if (has_ttf_ext(e1->d_name) && try_cjk_ttf(p1)) {
                ::closedir(d1);
                return true;
            }
            DIR* d2 = ::opendir(p1.c_str());
            if (!d2) continue;
            while (const dirent* e2 = ::readdir(d2)) {
                if (e2->d_name[0] == '.') continue;
                if (has_ttf_ext(e2->d_name)) {
                    const std::string p2 = p1 + "/" + e2->d_name;
                    if (try_cjk_ttf(p2)) {
                        ::closedir(d2);
                        ::closedir(d1);
                        return true;
                    }
                }
            }
            ::closedir(d2);
        }
        ::closedir(d1);
    }

    return false;
}

std::uint32_t FontEngine::lookup_ttf_cmap(char32_t cp) const noexcept {
    if (!ttf_valid_) return 0;
    const auto ucp = static_cast<std::uint32_t>(cp);

    // 1. Prefer Format 12 (full 32-bit Unicode including Plane-2 ExtB)
    if (cmap_fmt12_off_ != 0 && static_cast<std::uint64_t>(cmap_fmt12_off_) + 16ULL <= ttf_bytes_.size()) {
        const auto* sub = ttf_bytes_.data() + cmap_fmt12_off_;
        const std::uint32_t ngroups = read_be<std::uint32_t>(sub + 12);
        if (static_cast<std::uint64_t>(cmap_fmt12_off_) + 16ULL + static_cast<std::uint64_t>(ngroups) * 12ULL <=
            ttf_bytes_.size()) {
            std::uint32_t lo = 0;
            std::uint32_t hi = ngroups;
            while (lo < hi) {
                const std::uint32_t mid = lo + ((hi - lo) >> 1);
                const auto* g = sub + 16 + static_cast<std::size_t>(mid) * 12;
                const std::uint32_t start_cp = read_be<std::uint32_t>(g);
                const std::uint32_t end_cp = read_be<std::uint32_t>(g + 4);
                if (ucp < start_cp) {
                    hi = mid;
                } else if (ucp > end_cp) {
                    lo = mid + 1;
                } else {
                    const std::uint32_t start_gid = read_be<std::uint32_t>(g + 8);
                    const std::uint64_t gid = static_cast<std::uint64_t>(start_gid) + (ucp - start_cp);
                    return (gid < num_glyphs_) ? static_cast<std::uint32_t>(gid) : 0u;
                }
            }
        }
    }

    // 2. Fallback to Format 4 (BMP <= U+FFFF)
    if (ucp <= 0xFFFFu && cmap_fmt4_off_ != 0 &&
        static_cast<std::uint64_t>(cmap_fmt4_off_) + 14ULL <= ttf_bytes_.size()) {
        const auto* sub = ttf_bytes_.data() + cmap_fmt4_off_;
        const std::uint16_t seg_count_x2 = read_be<std::uint16_t>(sub + 6);
        const std::uint16_t seg_count = seg_count_x2 / 2;
        const std::uint64_t header_need = 16ULL + static_cast<std::uint64_t>(seg_count) * 8ULL;
        if (seg_count > 0 && static_cast<std::uint64_t>(cmap_fmt4_off_) + header_need <= ttf_bytes_.size()) {
            const auto* end_codes = sub + 14;
            const auto* start_codes = end_codes + seg_count_x2 + 2;
            const auto* id_deltas = start_codes + seg_count_x2;
            const auto* id_range_offs = id_deltas + seg_count_x2;

            std::uint16_t lo = 0;
            std::uint16_t hi = seg_count;
            while (lo < hi) {
                const std::uint16_t mid = static_cast<std::uint16_t>(lo + ((hi - lo) >> 1));
                const std::uint16_t ec = read_be<std::uint16_t>(end_codes + mid * 2);
                if (ec < ucp) {
                    lo = static_cast<std::uint16_t>(mid + 1);
                } else {
                    hi = mid;
                }
            }
            if (lo < seg_count) {
                const std::uint16_t sc = read_be<std::uint16_t>(start_codes + lo * 2);
                const std::uint16_t ec = read_be<std::uint16_t>(end_codes + lo * 2);
                if (ucp >= sc && ucp <= ec) {
                    const std::uint16_t delta = read_be<std::uint16_t>(id_deltas + lo * 2);
                    const std::uint16_t roff = read_be<std::uint16_t>(id_range_offs + lo * 2);
                    if (roff == 0) {
                        const std::uint16_t gid = static_cast<std::uint16_t>((ucp + delta) & 0xFFFFu);
                        return (gid < num_glyphs_) ? gid : 0u;
                    }
                    const auto* roff_ptr = id_range_offs + lo * 2;
                    const std::size_t idx_off =
                        static_cast<std::size_t>(roff_ptr - ttf_bytes_.data()) +
                        roff + static_cast<std::size_t>(ucp - sc) * 2;
                    if (idx_off + 2 <= ttf_bytes_.size()) {
                        const std::uint16_t raw_gid = read_be<std::uint16_t>(ttf_bytes_.data() + idx_off);
                        if (raw_gid == 0) return 0u;
                        const std::uint16_t gid = static_cast<std::uint16_t>((raw_gid + delta) & 0xFFFFu);
                        return (gid < num_glyphs_) ? gid : 0u;
                    }
                }
            }
        }
    }
    return 0;
}

bool FontEngine::extract_glyph_segments(std::uint32_t glyph_id,
                                        float m00, float m01, float m10, float m11,
                                        float dx, float dy,
                                        int depth,
                                        std::vector<LineSeg>& out_segs) const {
    if (depth > 8 || glyph_id >= num_glyphs_) return false;

    std::uint32_t g0 = 0;
    std::uint32_t g1 = 0;
    const auto* loca_base = ttf_bytes_.data() + off_loca_;
    if (index_to_loc_fmt_ == 0) {
        g0 = static_cast<std::uint32_t>(read_be<std::uint16_t>(loca_base + glyph_id * 2)) * 2u;
        g1 = static_cast<std::uint32_t>(read_be<std::uint16_t>(loca_base + (glyph_id + 1) * 2)) * 2u;
    } else {
        g0 = read_be<std::uint32_t>(loca_base + glyph_id * 4);
        g1 = read_be<std::uint32_t>(loca_base + (glyph_id + 1) * 4);
    }

    if (g0 == g1) {
        // Empty contour glyph (e.g. U+0020 space) — valid!
        return true;
    }
    if (g0 > g1 || g1 > len_glyf_ ||
        static_cast<std::uint64_t>(off_glyf_) + g1 > ttf_bytes_.size() ||
        (g1 - g0) < 10) {
        return false;
    }

    const auto* gptr = ttf_bytes_.data() + off_glyf_ + g0;
    const std::size_t glen = g1 - g0;
    const std::int16_t num_contours = read_be<std::int16_t>(gptr);

    if (num_contours > 0) {
        // Simple glyph
        const auto nc = static_cast<std::size_t>(num_contours);
        if (10 + nc * 2 + 2 > glen) return false;
        std::vector<std::uint16_t> end_pts(nc);
        for (std::size_t i = 0; i < nc; ++i) {
            end_pts[i] = read_be<std::uint16_t>(gptr + 10 + i * 2);
        }
        const std::size_t num_pts = static_cast<std::size_t>(end_pts.back()) + 1;
        if (num_pts == 0 || num_pts > 4096) return false;

        const std::uint16_t insn_len = read_be<std::uint16_t>(gptr + 10 + nc * 2);
        std::size_t cur = 10 + nc * 2 + 2 + insn_len;
        if (cur > glen) return false;

        std::vector<std::uint8_t> flags(num_pts);
        for (std::size_t i = 0; i < num_pts;) {
            if (cur >= glen) return false;
            const auto f = static_cast<std::uint8_t>(gptr[cur++]);
            flags[i++] = f;
            if ((f & 0x08u) != 0) { // REPEAT_FLAG
                if (cur >= glen) return false;
                auto rep = static_cast<std::uint8_t>(gptr[cur++]);
                while (rep-- > 0 && i < num_pts) {
                    flags[i++] = f;
                }
            }
        }

        std::vector<ContourPoint> pts(num_pts);
        std::int32_t x = 0;
        for (std::size_t i = 0; i < num_pts; ++i) {
            const auto f = flags[i];
            if ((f & 0x02u) != 0) { // X_SHORT_VECTOR
                if (cur >= glen) return false;
                const int d = static_cast<std::uint8_t>(gptr[cur++]);
                x += ((f & 0x10u) != 0) ? d : -d;
            } else if ((f & 0x10u) == 0) {
                if (cur + 2 > glen) return false;
                x += read_be<std::int16_t>(gptr + cur);
                cur += 2;
            }
            pts[i].x = static_cast<float>(x);
            pts[i].on_curve = ((f & 0x01u) != 0);
        }

        std::int32_t y = 0;
        for (std::size_t i = 0; i < num_pts; ++i) {
            const auto f = flags[i];
            if ((f & 0x04u) != 0) { // Y_SHORT_VECTOR
                if (cur >= glen) return false;
                const int d = static_cast<std::uint8_t>(gptr[cur++]);
                y += ((f & 0x20u) != 0) ? d : -d;
            } else if ((f & 0x20u) == 0) {
                if (cur + 2 > glen) return false;
                y += read_be<std::int16_t>(gptr + cur);
                cur += 2;
            }
            pts[i].y = static_cast<float>(y);
        }

        // Apply composite affine transform into font space
        for (auto& p : pts) {
            const float tx = m00 * p.x + m01 * p.y + dx;
            const float ty = m10 * p.x + m11 * p.y + dy;
            p.x = tx;
            p.y = ty;
        }

        // Flatten each contour (handling implicit midpoints between consecutive off-curve points!)
        std::size_t c_start = 0;
        std::vector<ContourPoint> expanded;
        for (std::size_t c = 0; c < nc; ++c) {
            const std::size_t c_end = end_pts[c];
            if (c_end < c_start || c_end >= num_pts) return false;
            const std::size_t cnt = c_end - c_start + 1;
            if (cnt >= 2) {
                expanded.clear();
                // Ensure contour starts at an on-curve point (explicit or implicit midpoint)
                const ContourPoint& first = pts[c_start];
                const ContourPoint& last = pts[c_end];
                std::size_t begin_k = 0;
                if (first.on_curve) {
                    expanded.push_back(first);
                    begin_k = 1;
                } else if (last.on_curve) {
                    expanded.push_back(last);
                    begin_k = 0;
                } else {
                    expanded.push_back(ContourPoint{
                        .x = 0.5f * (last.x + first.x),
                        .y = 0.5f * (last.y + first.y),
                        .on_curve = true,
                    });
                    begin_k = 0;
                }

                for (std::size_t k = begin_k; k < cnt; ++k) {
                    const ContourPoint& cur_pt = pts[c_start + k];
                    if (!expanded.back().on_curve && !cur_pt.on_curve) {
                        // Insert implicit on-curve midpoint between two consecutive off-curve Bézier points
                        expanded.push_back(ContourPoint{
                            .x = 0.5f * (expanded.back().x + cur_pt.x),
                            .y = 0.5f * (expanded.back().y + cur_pt.y),
                            .on_curve = true,
                        });
                    }
                    expanded.push_back(cur_pt);
                }
                // Close loop back to expanded[0]
                if (!expanded.back().on_curve) {
                    // Final quadratic curve (prev_on, last_off, expanded[0])
                    expanded.push_back(expanded.front());
                } else if (expanded.back().x != expanded.front().x || expanded.back().y != expanded.front().y) {
                    expanded.push_back(expanded.front());
                }

                // Emit subdivided segments
                for (std::size_t i = 0; i + 1 < expanded.size();) {
                    const ContourPoint& p0 = expanded[i];
                    const ContourPoint& p1 = expanded[i + 1];
                    if (p1.on_curve) {
                        if (p0.y != p1.y || p0.x != p1.x) {
                            out_segs.push_back({p0.x, p0.y, p1.x, p1.y});
                        }
                        ++i;
                    } else if (i + 2 < expanded.size()) {
                        const ContourPoint& p2 = expanded[i + 2];
                        constexpr int kSteps = 6;
                        float px = p0.x;
                        float py = p0.y;
                        for (int s = 1; s <= kSteps; ++s) {
                            const float t = static_cast<float>(s) / static_cast<float>(kSteps);
                            const float omt = 1.0f - t;
                            const float nx = omt * omt * p0.x + 2.0f * omt * t * p1.x + t * t * p2.x;
                            const float ny = omt * omt * p0.y + 2.0f * omt * t * p1.y + t * t * p2.y;
                            out_segs.push_back({px, py, nx, ny});
                            px = nx;
                            py = ny;
                        }
                        i += 2;
                    } else {
                        break;
                    }
                }
            }
            c_start = c_end + 1;
        }
        return true;
    }

    // Composite glyph (num_contours < 0): 53% of DroidSansFallbackFull.ttf CJK glyphs are composite!
    std::size_t cur = 10;
    std::uint16_t comp_flags = 0x0020u; // MORE_COMPONENTS
    while ((comp_flags & 0x0020u) != 0) {
        if (cur + 4 > glen) return false;
        comp_flags = read_be<std::uint16_t>(gptr + cur);
        const std::uint16_t child_gid = read_be<std::uint16_t>(gptr + cur + 2);
        cur += 4;

        float cdx = 0.0f;
        float cdy = 0.0f;
        if ((comp_flags & 0x0001u) != 0) { // ARG_1_AND_2_ARE_WORDS
            if (cur + 4 > glen) return false;
            if ((comp_flags & 0x0002u) != 0) { // ARGS_ARE_XY_VALUES
                cdx = static_cast<float>(read_be<std::int16_t>(gptr + cur));
                cdy = static_cast<float>(read_be<std::int16_t>(gptr + cur + 2));
            }
            cur += 4;
        } else {
            if (cur + 2 > glen) return false;
            if ((comp_flags & 0x0002u) != 0) {
                cdx = static_cast<float>(static_cast<std::int8_t>(gptr[cur]));
                cdy = static_cast<float>(static_cast<std::int8_t>(gptr[cur + 1]));
            }
            cur += 2;
        }

        float a = 1.0f, b = 0.0f, c = 0.0f, d = 1.0f;
        if ((comp_flags & 0x0008u) != 0) { // WE_HAVE_A_SCALE
            if (cur + 2 > glen) return false;
            a = d = static_cast<float>(read_be<std::int16_t>(gptr + cur)) / 16384.0f;
            cur += 2;
        } else if ((comp_flags & 0x0040u) != 0) { // WE_HAVE_AN_X_AND_Y_SCALE
            if (cur + 4 > glen) return false;
            a = static_cast<float>(read_be<std::int16_t>(gptr + cur)) / 16384.0f;
            d = static_cast<float>(read_be<std::int16_t>(gptr + cur + 2)) / 16384.0f;
            cur += 4;
        } else if ((comp_flags & 0x0080u) != 0) { // WE_HAVE_A_TWO_BY_TWO
            if (cur + 8 > glen) return false;
            a = static_cast<float>(read_be<std::int16_t>(gptr + cur)) / 16384.0f;
            b = static_cast<float>(read_be<std::int16_t>(gptr + cur + 2)) / 16384.0f;
            c = static_cast<float>(read_be<std::int16_t>(gptr + cur + 4)) / 16384.0f;
            d = static_cast<float>(read_be<std::int16_t>(gptr + cur + 6)) / 16384.0f;
            cur += 8;
        }

        // Compose parent transform * child transform (TrueType row-vector convention: x' = a*x + c*y + cdx)
        const float nm00 = m00 * a + m01 * b;
        const float nm01 = m00 * c + m01 * d;
        const float nm10 = m10 * a + m11 * b;
        const float nm11 = m10 * c + m11 * d;
        const float ndx = m00 * cdx + m01 * cdy + dx;
        const float ndy = m10 * cdx + m11 * cdy + dy;

        if (!extract_glyph_segments(child_gid, nm00, nm01, nm10, nm11, ndx, ndy, depth + 1, out_segs)) {
            return false;
        }
    }
    return true;
}

bool FontEngine::rasterize_ttf_glyph(std::uint32_t glyph_id, GlyphBitmap& out) const {
    if (!ttf_valid_ || glyph_id == 0 || glyph_id >= num_glyphs_) return false;

    const float scale = static_cast<float>(pixel_size_) / static_cast<float>(units_per_em_);

    // Read horizontal advance from 'hmtx'
    std::uint16_t adv_units = units_per_em_;
    const std::uint32_t hm_idx = std::min<std::uint32_t>(glyph_id, num_hmetrics_ - 1);
    if (static_cast<std::size_t>(hm_idx) * 4 + 2 <= len_hmtx_) {
        adv_units = read_be<std::uint16_t>(ttf_bytes_.data() + off_hmtx_ + static_cast<std::size_t>(hm_idx) * 4);
    }
    const int adv_px = std::max(4, static_cast<int>(std::lround(static_cast<float>(adv_units) * scale)));

    std::vector<LineSeg> segs;
    segs.reserve(128);
    if (!extract_glyph_segments(glyph_id, 1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0, segs)) {
        return false;
    }

    if (segs.empty()) {
        // Space or blank glyph
        out.width = 0;
        out.height = 0;
        out.bearing_x = 0;
        out.bearing_y = 0;
        out.advance_x = adv_px;
        out.from_truetype = true;
        out.alpha.clear();
        return true;
    }

    // Transform segments to pixel coordinates (Y pointing downward, origin at baseline (0, 0))
    float min_x = 1e9f, max_x = -1e9f, min_y = 1e9f, max_y = -1e9f;
    for (auto& s : segs) {
        s.x0 *= scale;
        s.y0 = -s.y0 * scale;
        s.x1 *= scale;
        s.y1 = -s.y1 * scale;
        min_x = std::min({min_x, s.x0, s.x1});
        max_x = std::max({max_x, s.x0, s.x1});
        min_y = std::min({min_y, s.y0, s.y1});
        max_y = std::max({max_y, s.y0, s.y1});
    }

    const int ix0 = static_cast<int>(std::floor(min_x));
    const int iy0 = static_cast<int>(std::floor(min_y));
    const int ix1 = static_cast<int>(std::ceil(max_x));
    const int iy1 = static_cast<int>(std::ceil(max_y));
    const int bw = std::clamp(ix1 - ix0, 1, 128);
    const int bh = std::clamp(iy1 - iy0, 1, 128);

    std::vector<float> accum(static_cast<std::size_t>(bw * bh), 0.0f);

    struct Crossing {
        float x;
        int dir;
    };
    std::vector<Crossing> crossings;
    crossings.reserve(32);

    // 4x vertical supersampling + exact horizontal pixel coverage under NON-ZERO WINDING rule!
    constexpr int kSubY = 4;
    constexpr float kSubWeight = 1.0f / static_cast<float>(kSubY);

    for (int py = 0; py < bh; ++py) {
        for (int sub = 0; sub < kSubY; ++sub) {
            const float scan_y = static_cast<float>(iy0 + py) + (static_cast<float>(sub) + 0.5f) * kSubWeight;
            crossings.clear();

            for (const auto& s : segs) {
                if ((s.y0 <= scan_y && s.y1 > scan_y) || (s.y1 <= scan_y && s.y0 > scan_y)) {
                    const float t = (scan_y - s.y0) / (s.y1 - s.y0);
                    const float cx = s.x0 + t * (s.x1 - s.x0) - static_cast<float>(ix0);
                    const int dir = (s.y1 > s.y0) ? 1 : -1;
                    crossings.push_back({cx, dir});
                }
            }
            if (crossings.size() < 2) continue;

            std::sort(crossings.begin(), crossings.end(), [](const Crossing& a, const Crossing& b) {
                return a.x < b.x;
            });

            int winding = 0;
            float span_start = 0.0f;
            for (const auto& cr : crossings) {
                const int prev_w = winding;
                winding += cr.dir;
                if (prev_w == 0 && winding != 0) {
                    span_start = cr.x;
                } else if (prev_w != 0 && winding == 0) {
                    const float x_left = std::clamp(span_start, 0.0f, static_cast<float>(bw));
                    const float x_right = std::clamp(cr.x, 0.0f, static_cast<float>(bw));
                    if (x_right > x_left) {
                        const int px_beg = std::max(0, static_cast<int>(std::floor(x_left)));
                        const int px_end = std::min(bw - 1, static_cast<int>(std::floor(x_right)));
                        for (int px = px_beg; px <= px_end; ++px) {
                            const float cell_l = std::max(x_left, static_cast<float>(px));
                            const float cell_r = std::min(x_right, static_cast<float>(px + 1));
                            if (cell_r > cell_l) {
                                accum[static_cast<std::size_t>(py * bw + px)] += (cell_r - cell_l) * kSubWeight;
                            }
                        }
                    }
                }
            }
        }
    }

    out.width = bw;
    out.height = bh;
    out.bearing_x = ix0;
    out.bearing_y = -iy0; // Distance above baseline
    out.advance_x = adv_px;
    out.from_truetype = true;
    out.alpha.resize(static_cast<std::size_t>(bw * bh));
    for (std::size_t i = 0; i < accum.size(); ++i) {
        const int v = static_cast<int>(std::lround(std::clamp(accum[i], 0.0f, 1.0f) * 255.0f));
        out.alpha[i] = static_cast<std::uint8_t>(v);
    }
    return true;
}

bool FontEngine::rasterize_fallback_glyph(char32_t cp, GlyphBitmap& out) const {
    if (ff16_data_.empty() || ff16_count_ == 0) return false;

    const auto ucp = static_cast<std::uint32_t>(cp);
    const auto* idx_base = ff16_data_.data() + 16;
    std::uint32_t lo = 0;
    std::uint32_t hi = ff16_count_;
    std::uint32_t found = UINT32_MAX;

    while (lo < hi) {
        const std::uint32_t mid = lo + ((hi - lo) >> 1);
        const std::uint32_t cur_cp = read_le<std::uint32_t>(idx_base + static_cast<std::size_t>(mid) * 8);
        if (cur_cp < ucp) {
            lo = mid + 1;
        } else if (cur_cp > ucp) {
            hi = mid;
        } else {
            found = mid;
            break;
        }
    }

    const int mult = (pixel_size_ >= 28) ? 2 : 1;

    if (found == UINT32_MAX) {
        if (cp == U' ') {
            out.width = 0;
            out.height = 0;
            out.bearing_x = 0;
            out.bearing_y = 14 * mult;
            out.advance_x = 8 * mult;
            out.from_truetype = false;
            out.alpha.clear();
            return true;
        }
        // Synthesize a minimal crisp hollow box so unknown exotic symbols never crash or vanish silently
        const int w = ((cp < 0x80u) ? 8 : 16) * mult;
        const int h = 16 * mult;
        out.width = w;
        out.height = h;
        out.bearing_x = 0;
        out.bearing_y = 14 * mult;
        out.advance_x = w;
        out.from_truetype = false;
        out.alpha.assign(static_cast<std::size_t>(w * h), 0);
        for (int y = 2 * mult; y < h - 2 * mult; ++y) {
            for (int x = 1 * mult; x < w - 1 * mult; ++x) {
                if (y == 2 * mult || y == h - 2 * mult - 1 || x == 1 * mult || x == w - 1 * mult - 1) {
                    out.alpha[static_cast<std::size_t>(y * w + x)] = 200;
                }
            }
        }
        return true;
    }

    const std::uint16_t adv16 =
        read_le<std::uint16_t>(idx_base + static_cast<std::size_t>(found) * 8 + 4);
    const auto* bmp_base =
        ff16_data_.data() + 16 + static_cast<std::size_t>(ff16_count_) * 8 +
        static_cast<std::size_t>(found) * 32;

    const int src_w = std::clamp<int>(adv16, 8, 16);
    const int dst_w = src_w * mult;
    const int dst_h = 16 * mult;

    out.width = dst_w;
    out.height = dst_h;
    out.bearing_x = 0;
    out.bearing_y = 14 * mult;
    out.advance_x = dst_w;
    out.from_truetype = false;
    out.alpha.assign(static_cast<std::size_t>(dst_w * dst_h), 0);

    for (int r = 0; r < 16; ++r) {
        const std::uint16_t row_bits = read_le<std::uint16_t>(bmp_base + r * 2);
        if (row_bits == 0) continue;
        for (int c = 0; c < src_w; ++c) {
            if (((row_bits >> (15 - c)) & 1u) != 0) {
                for (int dy = 0; dy < mult; ++dy) {
                    for (int dx = 0; dx < mult; ++dx) {
                        out.alpha[static_cast<std::size_t>((r * mult + dy) * dst_w + (c * mult + dx))] = 255;
                    }
                }
            }
        }
    }
    return true;
}

const GlyphBitmap& FontEngine::render_codepoint(char32_t cp) {
    const std::uint64_t cache_key =
        (static_cast<std::uint64_t>(static_cast<std::uint32_t>(pixel_size_)) << 32) |
        static_cast<std::uint32_t>(cp);

    if (auto it = glyph_cache_.find(cache_key); it != glyph_cache_.end()) {
        return it->second;
    }
    if (glyph_cache_.size() >= 2048) {
        glyph_cache_.clear();
    }

    GlyphBitmap bmp;
    bool ok = false;
    if (ttf_valid_) {
        if (cp == U' ') {
            const std::uint32_t sgid = lookup_ttf_cmap(cp);
            if (sgid != 0) {
                ok = rasterize_ttf_glyph(sgid, bmp);
            }
        } else {
            const std::uint32_t gid = lookup_ttf_cmap(cp);
            if (gid != 0) {
                ok = rasterize_ttf_glyph(gid, bmp);
            }
        }
    }
    if (!ok) {
        (void)rasterize_fallback_glyph(cp, bmp);
    }

    auto [ins_it, _] = glyph_cache_.emplace(cache_key, std::move(bmp));
    return ins_it->second;
}

int FontEngine::measure_utf8_width(std::string_view text) {
    int w = 0;
    while (!text.empty()) {
        const char32_t cp = utf8::decode_next(text);
        w += render_codepoint(cp).advance_x;
    }
    return w;
}

} // namespace flypy
