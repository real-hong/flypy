#include "test_framework.hpp"
#include "core/ime_session.hpp"
#include "embedded_resources.hpp"

#include <string>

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
