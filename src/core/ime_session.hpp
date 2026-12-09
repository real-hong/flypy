#pragma once

#include "core/config.hpp"
#include "core/decoder.hpp"
#include "core/dictionary.hpp"
#include "core/punctuation.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace flypy {

enum class SessionState : std::uint8_t {
    IdleChinese = 0,
    Composing = 1,
    TempEnglish = 2,
    DirectEnglish = 3,
};

enum class KeyCode : std::uint16_t {
    Char = 0,       // Printable ASCII byte in `ch` (0x20..0x7E)
    Backspace,
    Delete,
    Enter,
    Escape,
    Tab,
    Up,
    Down,
    Left,
    Right,
    PageUp,
    PageDown,
    Home,
    End,
    ShiftTap,       // Bare Shift tap (< 250ms, no repeat/combo) from X11 frontend
    ToggleMode,     // Explicit mode toggle (Ctrl+Space or Ctrl+\)
};

enum KeyMod : std::uint8_t {
    kModNone  = 0,
    kModShift = 1 << 0,
    kModCtrl  = 1 << 1,
    kModAlt   = 1 << 2,
    kModSuper = 1 << 3,
};

struct KeyEvent {
    KeyCode code = KeyCode::Char;
    char ch = '\0';
    std::uint8_t mods = kModNone;

    [[nodiscard]] static constexpr KeyEvent ascii(char c, std::uint8_t m = kModNone) noexcept {
        return KeyEvent{.code = KeyCode::Char, .ch = c, .mods = m};
    }
    [[nodiscard]] static constexpr KeyEvent special(KeyCode kc, std::uint8_t m = kModNone) noexcept {
        return KeyEvent{.code = kc, .ch = '\0', .mods = m};
    }
};

struct VisibleCandidate {
    std::size_t label_index = 1; // 1..page_size
    std::string text;
    bool highlighted = false;
    bool from_user_dict = false;
};

struct PreeditView {
    bool visible = false;
    bool chinese_mode = true;
    bool temp_english = false;
    std::string selected_prefix;   // Already partially selected Chinese prefix (e.g. "小鹤")
    std::string segmented_code;    // Remaining formatted shuangpin (e.g. "ul'pb") or temp English buffer
    std::string raw_code;          // Full raw input buffer
    std::size_t page_index = 0;    // 0-based current page
    std::size_t total_pages = 0;
    std::vector<VisibleCandidate> page_candidates;
};

struct ProcessResult {
    bool handled = false;          // If false, frontend forwards original key event untouched
    bool mode_changed = false;
    std::string committed_text;    // UTF-8 text to commit to client application
    PreeditView preedit;
};

class ImeSession {
public:
    ImeSession(const SystemDictionary& sys_dict,
               UserDictionary* user_dict = nullptr,
               ImeConfig config = {});

    [[nodiscard]] ProcessResult process_key(const KeyEvent& ev);

    // Resets active composition (e.g. on XIM_RESET_IC / focus loss) without changing Chinese/English mode
    void reset_composition();

    void set_chinese_mode(bool enabled);
    [[nodiscard]] bool is_chinese_mode() const noexcept {
        return state_ != SessionState::DirectEnglish;
    }
    [[nodiscard]] SessionState state() const noexcept { return state_; }
    [[nodiscard]] const ImeConfig& config() const noexcept { return config_; }
    void set_config(const ImeConfig& cfg);

    [[nodiscard]] PreeditView current_preedit_view() const;
    [[nodiscard]] const std::vector<Candidate>& all_candidates() const noexcept { return candidates_; }

private:
    struct PartialSelection {
        std::string committed_utf8;
        std::size_t prev_raw_cursor = 0;
        std::uint32_t vocab_id = kInvalidWordId;
        float backoff = 0.0f;
    };

    void refresh_candidates();
    [[nodiscard]] ProcessResult select_page_candidate(std::size_t slot_in_page);
    [[nodiscard]] bool delete_user_candidate_in_page(std::size_t slot_in_page);
    [[nodiscard]] std::string composed_partial_prefix() const;

    const SystemDictionary& sys_dict_;
    UserDictionary* user_dict_ = nullptr;
    BigramBeamDecoder decoder_;
    PunctuationEngine punct_;
    ImeConfig config_;

    SessionState state_ = SessionState::IdleChinese;
    std::string raw_code_;
    std::size_t raw_cursor_ = 0;
    std::vector<PartialSelection> partial_stack_;

    std::string temp_english_buf_;

    std::vector<Candidate> candidates_;
    std::size_t page_index_ = 0;
    std::size_t highlight_in_page_ = 0;
};

} // namespace flypy
