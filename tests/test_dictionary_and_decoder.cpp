#include "test_framework.hpp"
#include "core/decoder.hpp"
#include "core/dictionary.hpp"
#include "core/ime_session.hpp"
#include "core/platform_nosudo.hpp"
#include "core/utf8.hpp"
#include "embedded_resources.hpp"

#include <algorithm>
#include <fstream>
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

FLYPY_TEST(DictionaryAndDecoder, InternalFlypIndexCorruptionAndMmapFileLoading) {
    const auto valid_span = embedded::system_dictionary_bytes();
    const auto recompute_crc = [](std::vector<std::byte>& b) {
        const std::uint32_t crc = compute_crc32(std::span<const std::byte>(b).subspan(sizeof(BinaryDictHeader)));
        write_le<std::uint32_t>(b.data() + 36, crc);
    };

    const auto trie_nodes_off = read_le<std::uint32_t>(valid_span.data() + 44);
    const auto words_off = read_le<std::uint32_t>(valid_span.data() + 40);
    const auto bigram_rows_off = read_le<std::uint32_t>(valid_span.data() + 64);
    const auto syl_pool_off = read_le<std::uint32_t>(valid_span.data() + 72);

    // 1. Corrupt BinaryTrieNode::edge_end > trie_edge_count (with valid CRC32 & verify_crc=false)
    {
        std::vector<std::byte> b(valid_span.begin(), valid_span.end());
        write_le<std::uint32_t>(b.data() + trie_nodes_off + 4, 0x7FFFFFFFu);
        recompute_crc(b);
        SystemDictionary d;
        EXPECT_FALSE(d.load_from_memory(b, /*verify_crc=*/true).has_value());
        EXPECT_FALSE(d.load_from_memory(b, /*verify_crc=*/false).has_value());
    }

    // 2. Corrupt BinaryTrieNode::word_begin > word_end (unsigned underflow guard)
    {
        std::vector<std::byte> b(valid_span.begin(), valid_span.end());
        write_le<std::uint32_t>(b.data() + trie_nodes_off + 8, 100u);
        write_le<std::uint32_t>(b.data() + trie_nodes_off + 12, 50u);
        recompute_crc(b);
        SystemDictionary d;
        EXPECT_FALSE(d.load_from_memory(b, /*verify_crc=*/true).has_value());
    }

    // 3. Corrupt CSR bigram_rows offset > bigram_edge_count
    {
        std::vector<std::byte> b(valid_span.begin(), valid_span.end());
        write_le<std::uint32_t>(b.data() + bigram_rows_off + 4, 0x7FFFFFFFu);
        recompute_crc(b);
        SystemDictionary d;
        EXPECT_FALSE(d.load_from_memory(b, /*verify_crc=*/true).has_value());
    }

    // 4. Corrupt SyllableId >= ShuangpinTable::syllable_count()
    {
        std::vector<std::byte> b(valid_span.begin(), valid_span.end());
        write_le<std::uint16_t>(b.data() + syl_pool_off, 9999u);
        recompute_crc(b);
        SystemDictionary d;
        EXPECT_FALSE(d.load_from_memory(b, /*verify_crc=*/true).has_value());
    }

    // 5. Corrupt BinaryWordRecord::vocab_id >= vocab_count
    {
        std::vector<std::byte> b(valid_span.begin(), valid_span.end());
        write_le<std::uint32_t>(b.data() + words_off + 8, 0x7FFFFFFFu);
        recompute_crc(b);
        SystemDictionary d;
        EXPECT_FALSE(d.load_from_memory(b, /*verify_crc=*/true).has_value());
    }

    // 6. Test SystemDictionary::load_from_file mmap lifecycle & move semantics
    const std::string tmp_dict = "/tmp/flypy_mmap_dict_" + std::to_string(static_cast<long>(::getpid())) + ".dict";
    {
        std::ofstream ofs(tmp_dict, std::ios::binary | std::ios::trunc);
        ofs.write(reinterpret_cast<const char*>(valid_span.data()), static_cast<std::streamsize>(valid_span.size()));
    }
    {
        SystemDictionary d_file;
        ASSERT_TRUE(d_file.load_from_file(tmp_dict, /*verify_crc=*/true).has_value());
        EXPECT_EQ(d_file.word_count(), get_sys_dict().word_count());
        SystemDictionary d_moved(std::move(d_file));
        EXPECT_TRUE(d_moved.is_loaded());
        EXPECT_FALSE(d_moved.lookup_by_utf8("小鹤").empty());
    }
    ::unlink(tmp_dict.c_str());
    SystemDictionary d_missing;
    EXPECT_FALSE(d_missing.load_from_file(tmp_dict + ".missing").has_value());
}

FLYPY_TEST(DictionaryAndDecoder, CrossProcessDeleteNonResurrectionProbationaryAndAbbrevSafety) {
    const auto& sys = get_sys_dict();
    const std::string ufile = "/tmp/flypy_udict_xproc_" + std::to_string(static_cast<long>(::getpid())) + ".tsv";
    ::unlink(ufile.c_str());

    // 1. Cross-process deletion MUST NOT be resurrected by another running flypy process (H1)
    {
        UserDictionary seed;
        ASSERT_TRUE(seed.load(ufile));
        seed.record_selection("hefw", "鹤飞", /*is_auto_composed=*/false);
        ASSERT_TRUE(seed.flush());
    }
    {
        UserDictionary proc_a;
        UserDictionary proc_b;
        ASSERT_TRUE(proc_a.load(ufile));
        ASSERT_TRUE(proc_b.load(ufile));
        ASSERT_EQ(proc_b.lookup_exact("hefw").size(), 1u);

        // Process A deletes "鹤飞" and flushes to disk
        EXPECT_TRUE(proc_a.remove_entry("hefw", "鹤飞"));
        ASSERT_TRUE(proc_a.flush());

        // Process B records an unrelated phrase "阿爸" and flushes -> must merge disk state and DROP deleted "鹤飞"!
        proc_b.record_selection("aaba", "阿爸", /*is_auto_composed=*/false);
        ASSERT_TRUE(proc_b.flush());

        UserDictionary verify;
        ASSERT_TRUE(verify.load(ufile));
        EXPECT_TRUE(verify.lookup_exact("hefw").empty());
        EXPECT_EQ(verify.lookup_exact("aaba").size(), 1u);
    }

    // 2. Selecting AbbrevWord ("hf", "nhuj") or mixed apostrophe ("x'h'ulpb") MUST NOT hijack exact Shuangpin keys (H2)
    {
        UserDictionary udict;
        ASSERT_TRUE(udict.load(ufile));
        udict.record_selection("hefw", "鹤飞", /*is_auto_composed=*/false);

        ImeSession s(sys, &udict);
        // Type 2-key abbreviation "hf" and select user AbbrevWord "鹤飞"
        (void)s.process_key(KeyEvent::ascii('h'));
        (void)s.process_key(KeyEvent::ascii('f'));
        int hf_slot = -1;
        for (const auto& vc : s.current_preedit_view().page_candidates) {
            if (vc.text == "鹤飞") {
                hf_slot = static_cast<int>(vc.label_index);
                break;
            }
        }
        if (hf_slot >= 1) {
            EXPECT_EQ(s.process_key(KeyEvent::ascii(static_cast<char>('0' + hf_slot))).committed_text, "鹤飞");
        } else {
            s.reset_composition();
        }
        // "hf" (= hen "很") exact bucket MUST remain completely unpolluted!
        EXPECT_TRUE(udict.lookup_exact("hf").empty());

        // Direct record_selection with abbreviation/mismatched length or 5-char auto-phrase must be rejected
        udict.record_selection("nhuj", "你好世界", /*is_auto_composed=*/false);
        EXPECT_TRUE(udict.lookup_exact("nhuj").empty());
        EXPECT_TRUE(udict.lookup_abbreviation(ShuangpinTable::pack_abbrev_key("nu"), 8).empty());
        udict.record_selection("xhulpb", "小鹤双拼", /*is_auto_composed=*/true);
        EXPECT_TRUE(udict.lookup_exact("xhulpb").empty());
        udict.record_selection("womfduuivsgo", "我们都是中国", /*is_auto_composed=*/true); // 6 chars > kMaxAutoPhraseChars(4)
        EXPECT_TRUE(udict.lookup_exact("womfduuivsgo").empty());
    }

    // 3. Probationary auto-learning (hits=1 -> hits=2) AND novel multi-char user phrase recall inside sentences (M1)
    {
        ::unlink(ufile.c_str());
        UserDictionary udict;
        ASSERT_TRUE(udict.load(ufile));

        // Probationary auto-composed 3-char user name "张小鹤" ("vhxnhe", absent from SystemDictionary Trie)
        udict.record_selection("vhxnhe", "张小鹤", /*is_auto_composed=*/true);
        ASSERT_EQ(udict.lookup_exact("vhxnhe").size(), 1u);
        EXPECT_EQ(udict.lookup_exact("vhxnhe")[0]->total_hits(), 1u);

        // Confirm a second time -> promotes hits to 2 (full boost)
        udict.record_selection("vhxnhe", "张小鹤", /*is_auto_composed=*/false);
        EXPECT_EQ(udict.lookup_exact("vhxnhe")[0]->total_hits(), 2u);

        // Debounce check: flush_if_due within 100ms does not flush yet; >= 3000ms flushes cleanly
        EXPECT_TRUE(udict.is_dirty());
        const std::int64_t now = monotonic_ms();
        EXPECT_TRUE(udict.flush_if_due(now + 10, 3000));
        EXPECT_TRUE(udict.is_dirty());
        EXPECT_TRUE(udict.flush_if_due(now + 3500, 3000));
        EXPECT_FALSE(udict.is_dirty());

        BigramBeamDecoder dec(sys, &udict);
        // Standalone, sentence prefix ("张小鹤的"), and sentence suffix ("我是张小鹤") MUST all recall "张小鹤"!
        const auto c_solo = dec.decode("vhxnhe");
        ASSERT_FALSE(c_solo.empty());
        EXPECT_EQ(c_solo[0].text, "张小鹤");

        const auto c_pref = dec.decode("vhxnhede");
        ASSERT_FALSE(c_pref.empty());
        EXPECT_EQ(c_pref[0].text, "张小鹤的");

        const auto c_suff = dec.decode("hrykvhxnhe");
        ASSERT_FALSE(c_suff.empty());
        EXPECT_EQ(c_suff[0].text, "欢迎张小鹤");
        EXPECT_GE(candidate_rank(dec.decode("wouivhxnhe"), "我是张小鹤"), 0);
    }

    ::unlink(ufile.c_str());
}

FLYPY_TEST(DictionaryAndDecoder, ExplainQueryUmlautApostropheMnemonicAndEnableAbbrev) {
    const auto& sys = get_sys_dict();
    BigramBeamDecoder dec(sys);

    // 1. UTF-8 'ü' Pinyin query ("lüe") -> canonical "lve", Shuangpin "lt", mnemonic, and "略" candidate (M3)
    const auto q_lue = dec.explain_query("lüe");
    EXPECT_EQ(q_lue.summary_pinyin, "lve");
    EXPECT_EQ(q_lue.summary_flypy, "lt");
    EXPECT_FALSE(q_lue.summary_mnemonic.empty());
    EXPECT_GE(candidate_rank(q_lue.decoded_candidates, "略"), 0);

    // 2. Full Pinyin query ("shuang") -> "ul" + mnemonic mentioning U=sh & L=iang/uang (M3)
    const auto q_shuang = dec.explain_query("shuang");
    EXPECT_EQ(q_shuang.summary_flypy, "ul");
    EXPECT_NE(q_shuang.summary_mnemonic.find("U=sh"), std::string::npos);
    EXPECT_NE(q_shuang.summary_mnemonic.find("L=iang/uang"), std::string::npos);

    // 3. Multi-syllable apostrophe query ("xi'an") MUST NOT falsely claim 1-syllable "xian"/"xm" (M3)
    const auto q_xian = dec.explain_query("xi'an");
    EXPECT_TRUE(q_xian.summary_pinyin.empty());
    EXPECT_TRUE(q_xian.summary_flypy.empty());
    ASSERT_FALSE(q_xian.decoded_candidates.empty());
    EXPECT_EQ(q_xian.decoded_candidates[0].text, "西安");

    // 4. Multi-apostrophe DAG connectivity ("x'h'u'pb" -> "小鹤双拼", "w'm'd'j" -> "我们大家") (M2)
    const auto c_xhupb = dec.decode("x'h'u'pb");
    ASSERT_FALSE(c_xhupb.empty());
    EXPECT_EQ(c_xhupb[0].text, "小鹤双拼");
    EXPECT_GE(candidate_rank(dec.decode("w'm'd'j"), "我们大家"), 0);

    // 5. DecodeContext::enable_abbrev = false disables whole-word Jianpin ("xhup")
    DecodeContext no_abb;
    no_abb.enable_abbrev = false;
    EXPECT_EQ(candidate_rank(dec.decode("xhup", no_abb), "小鹤双拼"), -1);
    EXPECT_EQ(dec.decode("xhup")[0].text, "小鹤双拼");
}
