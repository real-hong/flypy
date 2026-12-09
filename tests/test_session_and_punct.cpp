#include "test_framework.hpp"
#include "core/config.hpp"
#include "core/ime_session.hpp"
#include "core/utf8.hpp"
#include "embedded_resources.hpp"

#include <fstream>
#include <string>
#include <unistd.h>

using namespace flypy;

namespace {

const SystemDictionary& shared_sys_dict() {
    static SystemDictionary dict = [] {
        SystemDictionary d;
        auto r = d.load_from_memory(embedded::system_dictionary_bytes(), /*verify_crc=*/true);
        if (!r) throw std::runtime_error(r.error());
        return d;
    }();
    return dict;
}

std::string type_ascii_sequence(ImeSession& s, std::string_view keys) {
    std::string out;
    for (char c : keys) {
        const auto r = s.process_key(KeyEvent::ascii(c));
        if (!r.committed_text.empty()) {
            out.append(r.committed_text);
        } else if (!r.handled) {
            out.push_back(c);
        }
    }
    return out;
}

} // namespace

FLYPY_TEST(SessionAndPunct, OutOfPageDigitIsSafeNoOp) {
    ImeConfig cfg;
    cfg.page_size = 5;
    ImeSession s(shared_sys_dict(), nullptr, cfg);

    (void)type_ascii_sequence(s, "xn");
    ASSERT_EQ(s.state(), SessionState::Composing);
    const auto pv = s.current_preedit_view();
    ASSERT_EQ(pv.page_candidates.size(), 5u);

    // Pressing '0', '6', '7', '8', '9' when page_size == 5 must NOT commit or crash!
    for (char d : {'0', '6', '7', '8', '9'}) {
        const auto r = s.process_key(KeyEvent::ascii(d));
        EXPECT_TRUE(r.handled);
        EXPECT_TRUE(r.committed_text.empty());
        EXPECT_EQ(s.state(), SessionState::Composing);
    }

    // Pressing '1' commits candidate #1 cleanly
    const auto r1 = s.process_key(KeyEvent::ascii('1'));
    EXPECT_TRUE(r1.handled);
    EXPECT_FALSE(r1.committed_text.empty());
    EXPECT_EQ(s.state(), SessionState::IdleChinese);
}

FLYPY_TEST(SessionAndPunct, TempEnglishHandlesDigitsHyphensAndDots) {
    ImeSession s(shared_sys_dict());

    // Uppercase letter enters TempEnglish where digits, '-', '+', '.' stay literal ASCII
    EXPECT_EQ(type_ascii_sequence(s, "CentOS7 "), "CentOS7");
    EXPECT_EQ(s.state(), SessionState::IdleChinese);

    // Mid-composition uppercase (e.g. "woA") transitions smoothly into TempEnglish
    EXPECT_EQ(type_ascii_sequence(s, "woA86-64 "), "woA86-64");
    EXPECT_EQ(type_ascii_sequence(s, "X86-64 "), "X86-64");
    EXPECT_EQ(type_ascii_sequence(s, "C++23 "), "C++23");
    EXPECT_EQ(type_ascii_sequence(s, "README.md"), "");
    const auto enter_res = s.process_key(KeyEvent::special(KeyCode::Enter));
    EXPECT_EQ(enter_res.committed_text, "README.md");
}

FLYPY_TEST(SessionAndPunct, SmartDigitDecimalIpAndTimeVsChinesePunct) {
    ImeSession s(shared_sys_dict());

    // Pass-through digits followed by '.' or ':' must remain half-width ASCII!
    EXPECT_EQ(type_ascii_sequence(s, "3.14"), "3.14");
    EXPECT_EQ(type_ascii_sequence(s, " "), " ");
    EXPECT_EQ(type_ascii_sequence(s, "192.168.1.1"), "192.168.1.1");
    EXPECT_EQ(type_ascii_sequence(s, " "), " ");
    EXPECT_EQ(type_ascii_sequence(s, "12:30"), "12:30");

    // Navigation key clears digit tracking so subsequent '.' becomes Chinese '。'
    (void)s.process_key(KeyEvent::special(KeyCode::Right));
    EXPECT_EQ(type_ascii_sequence(s, "."), "。");

    // Chinese composition followed by punctuation auto-commits top candidate + Chinese punct
    EXPECT_EQ(type_ascii_sequence(s, "xnheulpb!"), "小鹤双拼！");
    EXPECT_EQ(type_ascii_sequence(s, "woaivsgo."), "我爱中国。");
}

FLYPY_TEST(SessionAndPunct, FullChinesePunctuationAndQuotePairing) {
    ImeSession s(shared_sys_dict());
    EXPECT_EQ(type_ascii_sequence(s, "\"nihc \""), "“你好”");

    PunctuationEngine pe;
    EXPECT_EQ(*pe.translate('"'), "“");
    EXPECT_EQ(*pe.translate('"'), "”");
    EXPECT_EQ(*pe.translate('\''), "‘");
    EXPECT_EQ(*pe.translate('\''), "’");
    EXPECT_EQ(*pe.translate('\\'), "、");
    EXPECT_EQ(*pe.translate('^'), "……");
    EXPECT_EQ(*pe.translate('_'), "——");
    EXPECT_EQ(*pe.translate('$'), "￥");
    EXPECT_EQ(*pe.translate('`'), "·");
    EXPECT_EQ(*pe.translate('<'), "《");
    EXPECT_EQ(*pe.translate('>'), "》");
    EXPECT_EQ(*pe.translate('['), "【");
    EXPECT_EQ(*pe.translate(']'), "】");
    EXPECT_EQ(*pe.translate('('), "（");
    EXPECT_EQ(*pe.translate(')'), "）");
    EXPECT_FALSE(pe.translate('-').has_value());
    EXPECT_FALSE(pe.translate('=').has_value());
}

FLYPY_TEST(SessionAndPunct, BracketPagingVsIdleBracketsAndModeToggles) {
    ImeSession s(shared_sys_dict());

    // In IdleChinese, '[' and ']' emit 【 and 】
    EXPECT_EQ(type_ascii_sequence(s, "[]"), "【】");

    // In Composing, '['/']' and '-'/'=' flip pages
    (void)type_ascii_sequence(s, "ui"); // "shi" has many pages
    ASSERT_EQ(s.current_preedit_view().page_index, 0u);
    (void)s.process_key(KeyEvent::ascii(']'));
    EXPECT_EQ(s.current_preedit_view().page_index, 1u);
    (void)s.process_key(KeyEvent::ascii('='));
    EXPECT_EQ(s.current_preedit_view().page_index, 2u);
    (void)s.process_key(KeyEvent::ascii('['));
    EXPECT_EQ(s.current_preedit_view().page_index, 1u);
    (void)s.process_key(KeyEvent::ascii('-'));
    EXPECT_EQ(s.current_preedit_view().page_index, 0u);

    // Bare ShiftTap while composing commits raw letters and switches to DirectEnglish
    const auto st = s.process_key(KeyEvent::special(KeyCode::ShiftTap));
    EXPECT_TRUE(st.handled);
    EXPECT_EQ(st.committed_text, "ui");
    EXPECT_EQ(s.state(), SessionState::DirectEnglish);

    // In DirectEnglish, all letters and punctuation pass through
    EXPECT_EQ(type_ascii_sequence(s, "hello, world."), "hello, world.");

    // Ctrl+Space switches back to IdleChinese
    const auto tg = s.process_key(KeyEvent::ascii(' ', kModCtrl));
    EXPECT_TRUE(tg.handled);
    EXPECT_EQ(s.state(), SessionState::IdleChinese);
}

FLYPY_TEST(SessionAndPunct, ConfigLoadSaveClampingAndNonDefaultModes) {
    const std::string cfg_path = "/tmp/flypy_cfg_test_" + std::to_string(static_cast<long>(::getpid())) + ".ini";
    ::unlink(cfg_path.c_str());

    ImeConfig orig;
    orig.page_size = 7;
    orig.default_chinese_mode = false;
    orig.full_width_punctuation = false;
    orig.enable_abbrev = false;
    orig.pty_esc_switches_to_english = true;
    orig.dark_theme = false;
    orig.font_pixel_size = 24;
    orig.custom_font_path = "/tmp/my_cjk.ttf";
    orig.custom_sys_dict_path = "/tmp/my_sys.dict";

    ASSERT_TRUE(orig.save_to_file(cfg_path));
    const ImeConfig loaded = ImeConfig::load_from_file(cfg_path);
    EXPECT_EQ(loaded.page_size, 7u);
    EXPECT_FALSE(loaded.default_chinese_mode);
    EXPECT_FALSE(loaded.full_width_punctuation);
    EXPECT_FALSE(loaded.enable_abbrev);
    EXPECT_TRUE(loaded.pty_esc_switches_to_english);
    EXPECT_FALSE(loaded.dark_theme);
    EXPECT_EQ(loaded.font_pixel_size, 24);
    EXPECT_EQ(loaded.custom_font_path, "/tmp/my_cjk.ttf");
    EXPECT_EQ(loaded.custom_sys_dict_path, "/tmp/my_sys.dict");

    // Verify section headers, comments, whitespace, and numeric clamping
    {
        std::ofstream ofs(cfg_path, std::ios::trunc);
        ofs << "; comment line\n"
            << "[flypy]\n"
            << "  page_size = 99 \n"
            << "  font_pixel_size = 5 \n"
            << "  default_chinese_mode = yes\n"
            << "  full_width_punctuation = off\n"
            << "  pty_esc_switches_to_english = 1\n";
    }
    const ImeConfig clamped = ImeConfig::load_from_file(cfg_path);
    EXPECT_EQ(clamped.page_size, 9u);
    EXPECT_EQ(clamped.font_pixel_size, 14);
    EXPECT_TRUE(clamped.default_chinese_mode);
    EXPECT_FALSE(clamped.full_width_punctuation);
    EXPECT_TRUE(clamped.pty_esc_switches_to_english);
    ::unlink(cfg_path.c_str());

    // Non-default session behaviors: default_chinese_mode=false, full_width_punctuation=false, pty_esc_switches_to_english=true
    ImeSession s(shared_sys_dict(), nullptr, loaded);
    EXPECT_EQ(s.state(), SessionState::DirectEnglish);
    s.set_chinese_mode(true);
    EXPECT_EQ(s.state(), SessionState::IdleChinese);
    EXPECT_EQ(type_ascii_sequence(s, ".,!"), ".,!"); // half-width punctuation

    // Escape in IdleChinese with pty_esc_switches_to_english=true switches to DirectEnglish and passes Esc through
    const auto esc_r = s.process_key(KeyEvent::special(KeyCode::Escape));
    EXPECT_FALSE(esc_r.handled);
    EXPECT_TRUE(esc_r.mode_changed);
    EXPECT_EQ(s.state(), SessionState::DirectEnglish);
}

FLYPY_TEST(SessionAndPunct, TempEnglishUtf8BackspaceCtrlDeletePageBoundsAndPunctHighlight) {
    const std::string ufile = "/tmp/flypy_sess_ud_" + std::to_string(static_cast<long>(::getpid())) + ".tsv";
    ::unlink(ufile.c_str());
    UserDictionary udict;
    ASSERT_TRUE(udict.load(ufile));

    // 1. Regression for H4: Partial selection ("小鹤") -> uppercase 'A' -> TempEnglish -> Backspace across 3-byte UTF-8!
    {
        ImeSession s(shared_sys_dict(), &udict);
        (void)type_ascii_sequence(s, "xnheulpb");
        bool picked = false;
        for (int p = 0; p < 5 && !picked; ++p) {
            for (const auto& vc : s.current_preedit_view().page_candidates) {
                if (vc.text == "小鹤") {
                    (void)s.process_key(KeyEvent::ascii(static_cast<char>('0' + vc.label_index)));
                    picked = true;
                    break;
                }
            }
            if (!picked) (void)s.process_key(KeyEvent::special(KeyCode::PageDown));
        }
        ASSERT_TRUE(picked);
        ASSERT_EQ(s.current_preedit_view().selected_prefix, "小鹤");

        // Press 'A' -> transitions to TempEnglish with "小鹤ulpbA"
        (void)s.process_key(KeyEvent::ascii('A'));
        ASSERT_EQ(s.state(), SessionState::TempEnglish);
        EXPECT_EQ(s.current_preedit_view().segmented_code, "小鹤ulpbA");

        // Backspace 5 ASCII chars ('A','b','p','l','u') + 1 multi-byte Hanzi ('鹤') -> MUST equal valid UTF-8 "小"!
        for (int i = 0; i < 6; ++i) {
            (void)s.process_key(KeyEvent::special(KeyCode::Backspace));
        }
        const std::string rem = s.current_preedit_view().segmented_code;
        EXPECT_TRUE(utf8::is_valid(rem));
        EXPECT_EQ(rem, "小");

        // Final Backspace pops '小' and returns cleanly to IdleChinese
        (void)s.process_key(KeyEvent::special(KeyCode::Backspace));
        EXPECT_EQ(s.state(), SessionState::IdleChinese);
    }

    // 2. Regression for M4 & Ctrl+Delete: Ctrl+6..9 when page_size == 5 must NOT delete page-1 user phrases!
    {
        ImeConfig cfg;
        cfg.page_size = 5;
        for (int i = 0; i < 6; ++i) {
            const std::string word = "鹤" + utf8::encode_one(static_cast<char32_t>(U'一' + i));
            udict.record_selection("heyi", word, /*is_auto_composed=*/false);
        }
        ASSERT_EQ(udict.lookup_exact("heyi").size(), 6u);

        ImeSession s(shared_sys_dict(), &udict, cfg);
        (void)type_ascii_sequence(s, "heyi");
        // Ctrl+6 on page 0 must be a strict no-op (must NOT delete index 5 on page 1!)
        (void)s.process_key(KeyEvent::ascii('6', kModCtrl));
        EXPECT_EQ(udict.lookup_exact("heyi").size(), 6u);

        // Move highlight Down to slot 1 and press Ctrl+Delete -> deletes slot 1 cleanly
        (void)s.process_key(KeyEvent::special(KeyCode::Down));
        (void)s.process_key(KeyEvent::special(KeyCode::Delete, kModCtrl));
        EXPECT_EQ(udict.lookup_exact("heyi").size(), 5u);
    }

    // 3. Regression for M5 + Up/Down cross-page wrap & PageUp:
    //    Highlighting non-zero candidate then pressing ',' commits highlighted candidate; unconsumed tail preserved!
    {
        ImeSession s(shared_sys_dict());
        (void)type_ascii_sequence(s, "ui");
        ASSERT_GE(s.current_preedit_view().page_candidates.size(), 5u);
        const std::string cand2 = s.current_preedit_view().page_candidates[1].text;

        // Cross-page Down 5 times -> page 1 slot 0, then Up -> page 0 slot 4, then PageDown/PageUp
        for (int i = 0; i < 5; ++i) (void)s.process_key(KeyEvent::special(KeyCode::Down));
        EXPECT_EQ(s.current_preedit_view().page_index, 1u);
        (void)s.process_key(KeyEvent::special(KeyCode::Up));
        EXPECT_EQ(s.current_preedit_view().page_index, 0u);
        (void)s.process_key(KeyEvent::special(KeyCode::PageDown));
        EXPECT_EQ(s.current_preedit_view().page_index, 1u);
        (void)s.process_key(KeyEvent::special(KeyCode::PageUp));
        EXPECT_EQ(s.current_preedit_view().page_index, 0u);

        // Move Down once to highlight slot 1 (cand2), then press ',' -> commits cand2 + "，"
        (void)s.process_key(KeyEvent::special(KeyCode::Down));
        const auto pr = s.process_key(KeyEvent::ascii(','));
        EXPECT_EQ(pr.committed_text, cand2 + "，");

        // Unconsumed raw tail ("ab" invalid pair after "xnhe") MUST NOT be dropped on punctuation auto-commit
        EXPECT_EQ(type_ascii_sequence(s, "xnheab."), "小鹤ab。");
    }

    // 4. Regression for M6 & M10: Ctrl+Space while partially composed preserves prefix; Ctrl+\ toggles back!
    {
        ImeSession s(shared_sys_dict());
        (void)type_ascii_sequence(s, "xnheulpb");
        bool picked = false;
        for (int p = 0; p < 5 && !picked; ++p) {
            for (const auto& vc : s.current_preedit_view().page_candidates) {
                if (vc.text == "小鹤") {
                    (void)s.process_key(KeyEvent::ascii(static_cast<char>('0' + vc.label_index)));
                    picked = true;
                    break;
                }
            }
            if (!picked) (void)s.process_key(KeyEvent::special(KeyCode::PageDown));
        }
        ASSERT_TRUE(picked);

        const auto r_space = s.process_key(KeyEvent::ascii(' ', kModCtrl));
        EXPECT_TRUE(r_space.handled);
        EXPECT_EQ(r_space.committed_text, "小鹤ulpb");
        EXPECT_EQ(s.state(), SessionState::DirectEnglish);

        const auto r_bslash = s.process_key(KeyEvent::ascii('\\', kModCtrl));
        EXPECT_TRUE(r_bslash.handled);
        EXPECT_TRUE(r_bslash.mode_changed);
        EXPECT_EQ(s.state(), SessionState::IdleChinese);

        // Enter while composing commits raw letters; Escape cancels composition
        (void)type_ascii_sequence(s, "xnhe");
        EXPECT_EQ(s.process_key(KeyEvent::special(KeyCode::Enter)).committed_text, "xnhe");
        (void)type_ascii_sequence(s, "xnhe");
        EXPECT_TRUE(s.process_key(KeyEvent::special(KeyCode::Escape)).committed_text.empty());
        EXPECT_EQ(s.state(), SessionState::IdleChinese);
    }

    ::unlink(ufile.c_str());
}
