#include "test_framework.hpp"
#include "core/shuangpin.hpp"
#include "core/utf8.hpp"

#include <algorithm>
#include <string>

using namespace flypy;

namespace {

std::string encode_str(std::string_view py) {
    const auto r = ShuangpinTable::encode_pinyin(py);
    if (!r.has_value()) return "";
    return std::string(r->data(), 2);
}

bool decoded_contains(char c1, char c2, std::string_view expected_py) {
    const auto span = ShuangpinTable::decode_pair(c1, c2);
    for (SyllableId sid : span) {
        if (ShuangpinTable::syllable_info(sid).pinyin == expected_py) {
            return true;
        }
    }
    return false;
}

} // namespace

FLYPY_TEST(Shuangpin, AllCanonicalSyllablesRoundTrip) {
    const std::size_t n = ShuangpinTable::syllable_count();
    ASSERT_GE(n, 417u);

    for (std::size_t i = 0; i < n; ++i) {
        const auto sid = static_cast<SyllableId>(i);
        const auto& info = ShuangpinTable::syllable_info(sid);
        ASSERT_FALSE(info.pinyin.empty());
        EXPECT_EQ(ShuangpinTable::find_syllable(info.pinyin), sid);

        const auto enc = ShuangpinTable::encode_pinyin(info.pinyin);
        ASSERT_TRUE(enc.has_value());
        EXPECT_EQ((*enc)[0], info.flypy_key[0]);
        EXPECT_EQ((*enc)[1], info.flypy_key[1]);
        EXPECT_TRUE(decoded_contains(info.flypy_key[0], info.flypy_key[1], info.pinyin));
    }
}

FLYPY_TEST(Shuangpin, Official26KeyMnemonicMatrix) {
    // Official Xiaohe 26-key layout verification:
    // Row 1: Q=iu, W=ei, E=e, R=uan, T=ue/ve, Y=un, U=sh/u, I=ch/i, O=o/uo, P=ie
    EXPECT_EQ(encode_str("qiu"), "qq");
    EXPECT_EQ(encode_str("wei"), "ww");
    EXPECT_EQ(encode_str("he"), "he");
    EXPECT_EQ(encode_str("ruan"), "rr");
    EXPECT_EQ(encode_str("quan"), "qr");
    EXPECT_EQ(encode_str("yue"), "yt");
    EXPECT_EQ(encode_str("lüe"), "lt");
    EXPECT_EQ(encode_str("nüe"), "nt");
    EXPECT_EQ(encode_str("yun"), "yy");
    EXPECT_EQ(encode_str("chun"), "iy");
    EXPECT_EQ(encode_str("shu"), "uu");
    EXPECT_EQ(encode_str("chi"), "ii");
    EXPECT_EQ(encode_str("wo"), "wo");
    EXPECT_EQ(encode_str("guo"), "go");
    EXPECT_EQ(encode_str("xie"), "xp");

    // Row 2: A=a, S=ong/iong, D=ai, F=en, G=eng, H=ang, J=an, K=ing/uai, L=iang/uang
    EXPECT_EQ(encode_str("ba"), "ba");
    EXPECT_EQ(encode_str("zhong"), "vs");
    EXPECT_EQ(encode_str("qiong"), "qs");
    EXPECT_EQ(encode_str("zai"), "zd");
    EXPECT_EQ(encode_str("fen"), "ff");
    EXPECT_EQ(encode_str("geng"), "gg");
    EXPECT_EQ(encode_str("fang"), "fh");
    EXPECT_EQ(encode_str("shan"), "uj");
    EXPECT_EQ(encode_str("ping"), "pk");
    EXPECT_EQ(encode_str("kuai"), "kk");
    EXPECT_EQ(encode_str("shuai"), "uk");
    EXPECT_EQ(encode_str("liang"), "ll");
    EXPECT_EQ(encode_str("shuang"), "ul");

    // Row 3: Z=ou, X=ia/ua, C=ao, V=zh/v/ui, B=in, N=iao, M=ian
    EXPECT_EQ(encode_str("zou"), "zz");
    EXPECT_EQ(encode_str("xia"), "xx");
    EXPECT_EQ(encode_str("hua"), "hx");
    EXPECT_EQ(encode_str("pao"), "pc");
    EXPECT_EQ(encode_str("lü"), "lv");
    EXPECT_EQ(encode_str("nü"), "nv");
    EXPECT_EQ(encode_str("zhui"), "vv");
    EXPECT_EQ(encode_str("shui"), "uv");
    EXPECT_EQ(encode_str("pin"), "pb");
    EXPECT_EQ(encode_str("xiao"), "xn");
    EXPECT_EQ(encode_str("mian"), "mm");
}

FLYPY_TEST(Shuangpin, ZeroInitialsAliasesAndLoMultiSyllable) {
    // 1-letter zero initials
    EXPECT_EQ(encode_str("a"), "aa");
    EXPECT_EQ(encode_str("o"), "oo");
    EXPECT_EQ(encode_str("e"), "ee");

    // 2-letter zero initials + compatibility aliases
    EXPECT_EQ(encode_str("ai"), "ai");
    EXPECT_EQ(encode_str("ei"), "ei");
    EXPECT_EQ(encode_str("ao"), "ao");
    EXPECT_EQ(encode_str("ou"), "ou");
    EXPECT_EQ(encode_str("er"), "er");
    EXPECT_EQ(encode_str("an"), "an");
    EXPECT_EQ(encode_str("en"), "en");

    EXPECT_TRUE(decoded_contains('a', 'd', "ai"));
    EXPECT_TRUE(decoded_contains('e', 'w', "ei"));
    EXPECT_TRUE(decoded_contains('a', 'c', "ao"));
    EXPECT_TRUE(decoded_contains('o', 'z', "ou"));
    EXPECT_TRUE(decoded_contains('a', 'j', "an"));
    EXPECT_TRUE(decoded_contains('e', 'f', "en"));

    // 3-letter zero initials
    EXPECT_EQ(encode_str("ang"), "ah");
    EXPECT_EQ(encode_str("eng"), "eg");

    // jqxy + u/v equivalence
    EXPECT_TRUE(decoded_contains('j', 'u', "ju"));
    EXPECT_TRUE(decoded_contains('j', 'v', "ju"));
    EXPECT_TRUE(decoded_contains('q', 'v', "qu"));
    EXPECT_TRUE(decoded_contains('x', 'v', "xu"));
    EXPECT_TRUE(decoded_contains('y', 'v', "yu"));

    // Sole 2-to-1 pair: 'lo' -> {"luo", "lo"}
    const auto lo_syls = ShuangpinTable::decode_pair('l', 'o');
    ASSERT_EQ(lo_syls.size(), 2u);
    EXPECT_EQ(ShuangpinTable::syllable_info(lo_syls[0]).pinyin, "luo");
    EXPECT_EQ(ShuangpinTable::syllable_info(lo_syls[1]).pinyin, "lo");

    // Invalid pairs rejected cleanly
    EXPECT_TRUE(ShuangpinTable::decode_pair('x', 'h').empty());
    EXPECT_TRUE(ShuangpinTable::decode_pair('u', 'p').empty());
    EXPECT_TRUE(ShuangpinTable::decode_pair('o', 'r').empty());
    EXPECT_TRUE(ShuangpinTable::decode_pair('r', 'k').empty());
    EXPECT_FALSE(ShuangpinTable::encode_pinyin("xyzzy").has_value());
}

FLYPY_TEST(Shuangpin, RawOffsetLatticeAndAbbreviationPacking) {
    // Apostrophe absorption into exact raw byte offsets
    const auto lat = ShuangpinTable::build_lattice("xn'he''ul'pb");
    EXPECT_EQ(lat.start_pos, 0u);
    EXPECT_EQ(lat.raw_len, 12u);
    ASSERT_FALSE(lat.edges_from[0].empty());
    EXPECT_EQ(lat.edges_from[0][0].end_pos, 3u); // "xn'" -> offset 3
    ASSERT_FALSE(lat.edges_from[3].empty());
    EXPECT_EQ(lat.edges_from[3][0].end_pos, 7u); // "he''" -> offset 7
    ASSERT_FALSE(lat.edges_from[7].empty());
    EXPECT_EQ(lat.edges_from[7][0].end_pos, 10u); // "ul'" -> offset 10
    ASSERT_FALSE(lat.edges_from[10].empty());
    EXPECT_EQ(lat.edges_from[10][0].end_pos, 12u); // "pb" -> offset 12

    // Multi-apostrophe abbreviation "x'h'u'p" must NOT explode into thousands of edges
    const auto ab_lat = ShuangpinTable::build_lattice("x'h'u'p");
    std::size_t total_edges = 0;
    for (const auto& vec : ab_lat.edges_from) total_edges += vec.size();
    EXPECT_LE(total_edges, 4u);
    EXPECT_NE(ab_lat.whole_word_abbrev_key, 0ULL);
    EXPECT_EQ(ab_lat.whole_word_abbrev_key, ShuangpinTable::pack_abbrev_key("xhup"));

    // MSB order check on pack_abbrev_key
    EXPECT_LT(ShuangpinTable::pack_abbrev_key("ab"), ShuangpinTable::pack_abbrev_key("ac"));
    EXPECT_LT(ShuangpinTable::pack_abbrev_key("xhup"), ShuangpinTable::pack_abbrev_key("xhuq"));
    EXPECT_EQ(ShuangpinTable::format_preedit_code("xnheulpb"), "xn'he'ul'pb");
}

FLYPY_TEST(Shuangpin, Utf8CodecValidationAndTerminalWidthTruncation) {
    // 1. Valid ASCII, BMP, Plane-2 ExtB (U+2BAC7 "𫫇"), and genuine 3-byte U+FFFD
    const std::string valid_mix = "A小鹤𫫇\xEF\xBF\xBD";
    EXPECT_TRUE(utf8::is_valid(valid_mix));
    EXPECT_EQ(utf8::codepoint_count(valid_mix), 5u);
    const auto cps = utf8::to_codepoints(valid_mix);
    ASSERT_EQ(cps.size(), 5u);
    EXPECT_EQ(cps[0], U'A');
    EXPECT_EQ(cps[1], U'小');
    EXPECT_EQ(cps[2], U'鹤');
    EXPECT_EQ(cps[3], U'\U0002BAC7');
    EXPECT_EQ(cps[4], U'\uFFFD');

    // 2. Rejected ill-formed UTF-8: overlongs, UTF-16 surrogates, > U+10FFFF, stray continuation, truncated
    const std::string_view bad_cases[] = {
        "\xC0\x80",             // Overlong 2-byte NUL
        "\xC1\xBF",             // Overlong 2-byte 0x7F
        "\xE0\x80\x80",         // Overlong 3-byte
        "\xE0\x9F\xBF",         // Overlong 3-byte 0x7FF
        "\xF0\x80\x80\x80",     // Overlong 4-byte
        "\xF0\x8F\xBF\xBF",     // Overlong 4-byte 0xFFFF
        "\xED\xA0\x80",         // High surrogate U+D800
        "\xED\xBF\xBF",         // Low surrogate U+DFFF
        "\xF4\x90\x80\x80",     // Out-of-range U+110000
        "\xF8\x88\x80\x80\x80", // 5-byte sequence
        "\x80",                 // Stray continuation byte
        "\xFF",                 // Invalid 0xFF byte
        "\xE4\xB8",             // Truncated 3-byte Hanzi
    };
    for (std::string_view bad : bad_cases) {
        EXPECT_FALSE(utf8::is_valid(bad));
    }

    // Truncated multi-byte sequence followed by ASCII 'a' must NOT swallow 'a'
    std::string_view trunc_plus_a = "\xE4\xB8" "a";
    EXPECT_EQ(utf8::decode_next(trunc_plus_a), U'\uFFFD');
    while (!trunc_plus_a.empty() && trunc_plus_a.front() != 'a') {
        EXPECT_EQ(utf8::decode_next(trunc_plus_a), U'\uFFFD');
    }
    ASSERT_EQ(trunc_plus_a, "a");
    EXPECT_EQ(utf8::decode_next(trunc_plus_a), U'a');
    EXPECT_TRUE(trunc_plus_a.empty());

    // Out-of-range/surrogate encode clamping to U+FFFD
    EXPECT_EQ(utf8::encode_one(0xD800u), "\xEF\xBF\xBD");
    EXPECT_EQ(utf8::encode_one(0x110000u), "\xEF\xBF\xBD");

    // 3. Terminal display column widths & codepoint-safe truncation
    EXPECT_EQ(utf8::char_display_width(U'\n'), 0);
    EXPECT_EQ(utf8::char_display_width(U'x'), 1);
    EXPECT_EQ(utf8::char_display_width(U'鹤'), 2);
    EXPECT_EQ(utf8::char_display_width(U'\U0002BAC7'), 2);
    EXPECT_EQ(utf8::char_display_width(U'\u2014'), 2); // '—' East-Asian ambiguous punctuation

    const std::string status = "A小鹤𫫇"; // widths: 1 + 2 + 2 + 2 = 7
    EXPECT_EQ(utf8::display_width(status), 7);
    // Odd max_cols = 4 before 2-col '鹤': must stop at "A小" (width 3) without splitting '鹤'
    const std::string_view t4 = utf8::truncate_to_cols(status, 4);
    EXPECT_EQ(t4, "A小");
    EXPECT_TRUE(utf8::is_valid(t4));
    EXPECT_LE(utf8::display_width(t4), 4);
    EXPECT_TRUE(utf8::truncate_to_cols(status, 0).empty());
}

FLYPY_TEST(Shuangpin, PinyinNormalizationMultiApostropheLatticeAndBounds) {
    // Uppercase, colon u:, UTF-8 Ü, and nasal interjections
    EXPECT_EQ(encode_str("SHUANG"), "ul");
    EXPECT_EQ(encode_str("LÜE"), "lt");
    EXPECT_EQ(encode_str("lu:e"), "lt");
    EXPECT_EQ(encode_str("nu:"), "nv");
    EXPECT_EQ(encode_str("r"), "er");
    EXPECT_EQ(encode_str("n"), "en");
    EXPECT_EQ(encode_str("ng"), "eg");
    EXPECT_EQ(encode_str("m"), "mu");
    EXPECT_EQ(encode_str("hm"), "hf");
    EXPECT_EQ(encode_str("hng"), "hg");

    // Multi-syllable apostrophes, stray colons, digits, or non-ü UTF-8 MUST be rejected (M3)
    EXPECT_FALSE(ShuangpinTable::encode_pinyin("xi'an").has_value());
    EXPECT_FALSE(ShuangpinTable::encode_pinyin(":a").has_value());
    EXPECT_FALSE(ShuangpinTable::encode_pinyin("shuang1").has_value());
    EXPECT_FALSE(ShuangpinTable::encode_pinyin("\xC3\xA0").has_value());
    EXPECT_FALSE(ShuangpinTable::encode_pinyin("小鹤").has_value());

    // Out-of-bounds SyllableId safe fallback without crash in Release/Debug (H3)
    const auto& inv = ShuangpinTable::syllable_info(9999);
    EXPECT_EQ(inv.id, kInvalidSyllable);
    EXPECT_TRUE(inv.pinyin.empty());

    // pack_abbrev_key & pack_syllable_initials boundary checks
    EXPECT_EQ(ShuangpinTable::pack_abbrev_key(""), 0ULL);
    EXPECT_EQ(ShuangpinTable::pack_abbrev_key("x"), 0ULL);
    EXPECT_NE(ShuangpinTable::pack_abbrev_key("abcdefgh"), 0ULL);  // Max length 8
    EXPECT_EQ(ShuangpinTable::pack_abbrev_key("abcdefghi"), 0ULL); // Length 9 -> rejected
    EXPECT_EQ(ShuangpinTable::pack_abbrev_key("ab1"), 0ULL);
    EXPECT_EQ(ShuangpinTable::pack_abbrev_key("XHUP"), ShuangpinTable::pack_abbrev_key("xhup"));

    const SyllableId syls4[] = {
        ShuangpinTable::find_syllable("xiao"),
        ShuangpinTable::find_syllable("he"),
        ShuangpinTable::find_syllable("shuang"),
        ShuangpinTable::find_syllable("pin"),
    };
    EXPECT_EQ(ShuangpinTable::pack_syllable_initials(syls4), ShuangpinTable::pack_abbrev_key("xhup"));

    // Lattice edge cases: explicit 2-key segments suppress false 4-char whole_word_abbrev_key (M2)
    const auto lat_2seg = ShuangpinTable::build_lattice("xn'he");
    EXPECT_EQ(lat_2seg.whole_word_abbrev_key, 0ULL);

    // 3+ single-initial segments remain connected in the DAG (M2)
    const auto lat_mixed = ShuangpinTable::build_lattice("x'h'u'pb");
    EXPECT_FALSE(lat_mixed.edges_from[0].empty());
    EXPECT_FALSE(lat_mixed.edges_from[2].empty());
    EXPECT_FALSE(lat_mixed.edges_from[4].empty());
    EXPECT_FALSE(lat_mixed.edges_from[6].empty());
    EXPECT_EQ(lat_mixed.whole_word_abbrev_key, 0ULL);

    const auto lat_all_apos = ShuangpinTable::build_lattice("'''");
    EXPECT_EQ(lat_all_apos.start_pos, 3u);
    EXPECT_EQ(lat_all_apos.whole_word_abbrev_key, 0ULL);

    const auto lat_upper = ShuangpinTable::build_lattice("XNHE");
    EXPECT_FALSE(lat_upper.edges_from[0].empty());
    EXPECT_FALSE(lat_upper.edges_from[2].empty());
}
