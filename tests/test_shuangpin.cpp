#include "test_framework.hpp"
#include "core/shuangpin.hpp"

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
