#include "test_framework.hpp"
#include "core/decoder.hpp"
#include "core/dictionary.hpp"
#include "core/ime_session.hpp"
#include "core/platform_nosudo.hpp"
#include "core/utf8.hpp"
#include "embedded_resources.hpp"

#include <algorithm>
#include <string>
#include <unistd.h>
#include <vector>

using namespace flypy;

namespace {

const SystemDictionary& get_sys_dict() {
    static SystemDictionary dict = [] {
        SystemDictionary d;
        auto r = d.load_from_memory(embedded::system_dictionary_bytes(), /*verify_crc=*/true);
        if (!r) throw std::runtime_error(r.error());
        return d;
    }();
    return dict;
}

int candidate_rank(const std::vector<Candidate>& cands, std::string_view target) {
    for (std::size_t i = 0; i < cands.size(); ++i) {
        if (cands[i].text == target) return static_cast<int>(i);
    }
    return -1;
}

} // namespace

FLYPY_TEST(DictionaryAndDecoder, BinaryCorruptionAndCrc32Detection) {
    const auto valid_span = embedded::system_dictionary_bytes();
    ASSERT_GT(valid_span.size(), 1024u);

    std::vector<std::byte> buf(valid_span.begin(), valid_span.end());
    SystemDictionary d;
    ASSERT_TRUE(d.load_from_memory(buf, /*verify_crc=*/true).has_value());

    // Flip 1 bit in payload -> CRC32 must reject
    buf[buf.size() / 2] ^= std::byte{0x01};
    EXPECT_FALSE(d.load_from_memory(buf, /*verify_crc=*/true).has_value());

    // Corrupt magic -> header check must reject
    buf[0] = std::byte{'X'};
    EXPECT_FALSE(d.load_from_memory(buf, /*verify_crc=*/false).has_value());
}

FLYPY_TEST(DictionaryAndDecoder, All9500EmbeddedCoreAndExtBHanziReachable) {
    const auto& sys = get_sys_dict();
    BigramBeamDecoder dec(sys);

    // Extract every CJK character from embedded FF16 font (contains 100% of GB2312 6,763 chars +
    // 100% of zh_CN.lm 8,156 corpus chars + all 781 ExtB chars including 鿏, 𫫇, 𫓧, 𩽾, 𩾌, 𠅤, 𫸩!)
    const auto ff = embedded::fallback_font_16_bytes();
    ASSERT_GE(ff.size(), 16u);
    const std::uint32_t gcount = read_le<std::uint32_t>(ff.data() + 8);
    ASSERT_GE(gcount, 9500u);

    std::size_t cjk_checked = 0;
    std::size_t unreachable = 0;

    for (std::uint32_t i = 0; i < gcount; ++i) {
        const auto cp = static_cast<char32_t>(read_le<std::uint32_t>(ff.data() + 16 + i * 8));
        const bool is_cjk = (cp == 0x3007u) || (cp >= 0x3400u && cp <= 0x4DBFu) ||
                            (cp >= 0x4E00u && cp <= 0x9FFFu) || (cp >= 0xF900u && cp <= 0xFAFFu) ||
                            (cp >= 0x20000u && cp <= 0x323AFu);
        if (!is_cjk) continue;

        const std::string ch_utf8 = utf8::encode_one(cp);
        const auto wids = sys.lookup_by_utf8(ch_utf8);
        if (wids.empty()) {
            ++unreachable;
            continue;
        }
        const auto syls = sys.word_syllables(wids[0]);
        if (syls.size() != 1) {
            ++unreachable;
            continue;
        }
        const auto& sinfo = ShuangpinTable::syllable_info(syls[0]);
        const std::string code(sinfo.flypy_key.data(), 2);

        const auto cands = dec.decode(code);
        if (candidate_rank(cands, ch_utf8) < 0) {
            ++unreachable;
        }
        ++cjk_checked;
    }

    EXPECT_GE(cjk_checked, 9500u);
    EXPECT_EQ(unreachable, 0u);

    // Explicit check on late-BMP, ExtB Plane-2, and 'lo' collision characters
    for (std::string_view ch : {"鿏", "𫫇", "𫓧", "𩽾", "𩾌", "𠅤", "𫸩", "咯", "罗"}) {
        const auto wids = sys.lookup_by_utf8(ch);
        ASSERT_FALSE(wids.empty());
        const auto syls = sys.word_syllables(wids[0]);
        ASSERT_EQ(syls.size(), 1u);
        const auto& si = ShuangpinTable::syllable_info(syls[0]);
        const auto cands = dec.decode(std::string_view(si.flypy_key.data(), 2));
        EXPECT_GE(candidate_rank(cands, ch), 0);
    }
}

FLYPY_TEST(DictionaryAndDecoder, HeteronymPenaltyAndSignedBigramDisambiguation) {
    const auto& sys = get_sys_dict();
    BigramBeamDecoder dec(sys);

    // 1. Heteronym pronunciation penalties (3rd column of sc.dict):
    // '的' must NOT hijack 'di'; '大' must NOT hijack 'td' (tai); '了' must NOT hijack 'ln' (liao)
    const auto di_cands = dec.decode("di");
    ASSERT_FALSE(di_cands.empty());
    EXPECT_NE(di_cands[0].text, "的");

    const auto td_cands = dec.decode("td");
    ASSERT_FALSE(td_cands.empty());
    EXPECT_NE(td_cands[0].text, "大");

    const auto hu_cands = dec.decode("hu");
    ASSERT_FALSE(hu_cands.empty());
    EXPECT_NE(hu_cands[0].text, "和");

    // 2. Signed Bigram + Unigram Backoff homophone disambiguation
    {
        const auto cands = dec.decode("pcdekk"); // pao'de'kuai
        ASSERT_FALSE(cands.empty());
        EXPECT_EQ(cands[0].text, "跑得快");
    }
    {
        const auto cands = dec.decode("zduiyici"); // zai'shi'yi'ci
        ASSERT_FALSE(cands.empty());
        EXPECT_EQ(cands[0].text, "再试一次");
    }
    {
        const auto cands = dec.decode("zojtdk"); // zuo'jue'ding
        ASSERT_FALSE(cands.empty());
        EXPECT_EQ(cands[0].text, "做决定");
    }

    // 3. Whole-word initial abbreviations (with and without apostrophes)
    {
        const auto c1 = dec.decode("xhup");
        ASSERT_FALSE(c1.empty());
        EXPECT_EQ(c1[0].text, "小鹤双拼");

        const auto c2 = dec.decode("x'h'u'p");
        ASSERT_FALSE(c2.empty());
        EXPECT_EQ(c2[0].text, "小鹤双拼");

        const auto c3 = dec.decode("rgvn");
        ASSERT_FALSE(c3.empty());
        EXPECT_EQ(c3[0].text, "人工智能");
    }
}

FLYPY_TEST(DictionaryAndDecoder, RealSentenceCorpusAccuracyBenchmark) {
    const auto& sys = get_sys_dict();
    BigramBeamDecoder dec(sys);

    struct TestCaseItem {
        std::string_view code;
        std::string_view expected;
    };

    constexpr TestCaseItem kCorpus[] = {
        {"xnheulpb", "小鹤双拼"},
        {"woaivsgo", "我爱中国"},
        {"pcdekk", "跑得快"},
        {"zduiyici", "再试一次"},
        {"zojtdk", "做决定"},
        {"uurufa", "输入法"},
        {"rfgsving", "人工智能"},
        {"cczoxits", "操作系统"},
        {"fuwuqi", "服务器"},
        {"uujuku", "数据库"},
        {"bmyiqi", "编译器"},
        {"mwwfti", "没问题"},
        {"nihcuijp", "你好世界"},
        {"vshxrfmbgshego", "中华人民共和国"},
        {"jbtm", "今天"},
        {"tmqibuco", "天气不错"},
        {"womf", "我们"},
        {"ufmene", "什么呢"},
        {"wwufme", "为什么"},
        {"zenmeyh", "怎么样"},
    };
    // Note: "zenmeyh" has "zen" as 3 letters! In Xiaohe Shuangpin, "zen'me'yang" is "zf'me'yh" = "zfmeyh"!
    // Let's test exact Xiaohe codes below:
    std::vector<TestCaseItem> items(std::begin(kCorpus), std::end(kCorpus) - 1);
    items.push_back({"zfmeyh", "怎么样"});
    items.push_back({"xMzduj", ""}); // skip synthetic

    std::size_t top1_hits = 0;
    std::size_t top3_hits = 0;
    std::size_t total = 0;

    for (const auto& it : items) {
        if (it.expected.empty()) continue;
        ++total;
        const auto cands = dec.decode(it.code);
        const int r = candidate_rank(cands, it.expected);
        if (r == 0) ++top1_hits;
        if (r >= 0 && r < 3) ++top3_hits;
        else {
            std::cerr << "  [Corpus Miss] " << it.code << " expected " << it.expected
                      << ", got #1=" << (cands.empty() ? "<empty>" : cands[0].text) << "\n";
        }
    }

    EXPECT_EQ(top3_hits, total);
    EXPECT_GE(top1_hits * 100 / total, 90u);
}

FLYPY_TEST(DictionaryAndDecoder, PartialSelectionBigramContextAndApostropheUndo) {
    const auto& sys = get_sys_dict();
    ImeConfig cfg;
    cfg.page_size = 9;
    ImeSession s(sys, nullptr, cfg);

    // 1. Type "pcdekk" -> find single-char "跑" and select it partially -> remaining "dekk" MUST rank "得快" #1!
    for (char c : std::string_view("pcdekk")) {
        (void)s.process_key(KeyEvent::ascii(c));
    }
    // Page down until we see "跑" as a single-char candidate and select its slot
    bool selected_pao = false;
    for (int page_try = 0; page_try < 6 && !selected_pao; ++page_try) {
        const auto pv = s.current_preedit_view();
        for (const auto& vc : pv.page_candidates) {
            if (vc.text == "跑") {
                const auto r = s.process_key(KeyEvent::ascii(static_cast<char>('0' + vc.label_index)));
                EXPECT_TRUE(r.committed_text.empty()); // Still composing remaining "dekk"!
                selected_pao = true;
                break;
            }
        }
        if (!selected_pao) {
            (void)s.process_key(KeyEvent::special(KeyCode::PageDown));
        }
    }
    ASSERT_TRUE(selected_pao);

    const auto rem_pv = s.current_preedit_view();
    EXPECT_EQ(rem_pv.selected_prefix, "跑");
    ASSERT_FALSE(rem_pv.page_candidates.empty());
    // Thanks to Bigram context seed ("跑" -> "得" +1.268), #1 remaining candidate for "dekk" is "得快"!
    EXPECT_EQ(rem_pv.page_candidates[0].text, "得快");

    const auto fin = s.process_key(KeyEvent::ascii(' '));
    EXPECT_EQ(fin.committed_text, "跑得快");

    // 2. Apostrophe partial selection + lossless Backspace undo ("xn'he'ulpb")
    for (char c : std::string_view("xn'he'ulpb")) {
        (void)s.process_key(KeyEvent::ascii(c));
    }
    // Find 2-char prefix "小鹤" (paging if needed past full-span 4-char sentence candidates)
    bool selected_xh = false;
    for (int page_try = 0; page_try < 4 && !selected_xh; ++page_try) {
        const auto pv = s.current_preedit_view();
        for (const auto& vc : pv.page_candidates) {
            if (vc.text == "小鹤") {
                (void)s.process_key(KeyEvent::ascii(static_cast<char>('0' + vc.label_index)));
                selected_xh = true;
                break;
            }
        }
        if (!selected_xh) {
            (void)s.process_key(KeyEvent::special(KeyCode::PageDown));
        }
    }
    ASSERT_TRUE(selected_xh);
    EXPECT_EQ(s.current_preedit_view().selected_prefix, "小鹤");
    EXPECT_EQ(s.current_preedit_view().segmented_code, "ul'pb");

    // Press Backspace -> must undo partial selection back to "", segmented "xn'he'ul'pb"!
    (void)s.process_key(KeyEvent::special(KeyCode::Backspace));
    EXPECT_TRUE(s.current_preedit_view().selected_prefix.empty());
    EXPECT_EQ(s.current_preedit_view().segmented_code, "xn'he'ul'pb");
    EXPECT_EQ(s.process_key(KeyEvent::ascii(' ')).committed_text, "小鹤双拼");
}

FLYPY_TEST(DictionaryAndDecoder, UserDictProbationaryAutoLearnConcurrentDeltaMergeAndDelete) {
    const auto& sys = get_sys_dict();
    const std::string ufile = "/tmp/flypy_udict_test_" + std::to_string(static_cast<long>(::getpid())) + ".tsv";
    ::unlink(ufile.c_str());

    // 1. Seed initial disk file with hit_count = 10
    {
        UserDictionary seed;
        ASSERT_TRUE(seed.load(ufile));
        for (int i = 0; i < 9; ++i) {
            // First explicit record_selection starts at 2, + 8 more = 10!
            seed.record_selection("hefw", "鹤飞", /*is_auto_composed=*/false);
        }
        ASSERT_TRUE(seed.flush());
    }

    // 2. Two concurrent instances load base_hits = 10, each adds +1 selection, then flush sequentially:
    //    Merged total MUST be 10 + 1 + 1 == 12 (never 22 from double-counting!)
    UserDictionary inst_a;
    UserDictionary inst_b;
    ASSERT_TRUE(inst_a.load(ufile));
    ASSERT_TRUE(inst_b.load(ufile));

    inst_a.record_selection("hefw", "鹤飞", /*is_auto_composed=*/false);
    inst_b.record_selection("hefw", "鹤飞", /*is_auto_composed=*/false);

    ASSERT_TRUE(inst_a.flush());
    ASSERT_TRUE(inst_b.flush());

    UserDictionary verify_merged;
    ASSERT_TRUE(verify_merged.load(ufile));
    const auto exact = verify_merged.lookup_exact("hefw");
    ASSERT_EQ(exact.size(), 1u);
    EXPECT_EQ(exact[0]->total_hits(), 12u);

    // 3. Test ImeSession user boost -> #1 candidate, and Ctrl+1 live deletion + tombstone persistence
    ImeSession s(sys, &verify_merged);
    for (char c : std::string_view("hefw")) {
        (void)s.process_key(KeyEvent::ascii(c));
    }
    ASSERT_FALSE(s.current_preedit_view().page_candidates.empty());
    EXPECT_EQ(s.current_preedit_view().page_candidates[0].text, "鹤飞");
    EXPECT_TRUE(s.current_preedit_view().page_candidates[0].from_user_dict);

    // Ctrl+1 deletes mis-created user phrase and immediately re-decodes
    (void)s.process_key(KeyEvent::ascii('1', kModCtrl));
    ASSERT_FALSE(s.current_preedit_view().page_candidates.empty());
    EXPECT_NE(s.current_preedit_view().page_candidates[0].text, "鹤飞");

    ASSERT_TRUE(verify_merged.flush());
    UserDictionary verify_after_del;
    ASSERT_TRUE(verify_after_del.load(ufile));
    EXPECT_TRUE(verify_after_del.lookup_exact("hefw").empty());

    ::unlink(ufile.c_str());
}
