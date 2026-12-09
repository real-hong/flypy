#include "core/ime_session.hpp"

#include <algorithm>

namespace flypy {

ImeSession::ImeSession(const SystemDictionary& sys_dict,
                       UserDictionary* user_dict,
                       ImeConfig config)
    : sys_dict_(sys_dict),
      user_dict_(user_dict),
      decoder_(sys_dict, user_dict),
      config_(std::move(config)),
      state_(config_.default_chinese_mode ? SessionState::IdleChinese : SessionState::DirectEnglish) {
    config_.page_size = std::clamp<std::size_t>(config_.page_size, 3, 9);
}

void ImeSession::set_config(const ImeConfig& cfg) {
    config_ = cfg;
    config_.page_size = std::clamp<std::size_t>(config_.page_size, 3, 9);
    if (state_ == SessionState::Composing) {
        refresh_candidates();
    }
}

void ImeSession::reset_composition() {
    raw_code_.clear();
    raw_cursor_ = 0;
    partial_stack_.clear();
    temp_english_buf_.clear();
    candidates_.clear();
    page_index_ = 0;
    highlight_in_page_ = 0;
    punct_.reset_context();
    if (state_ != SessionState::DirectEnglish) {
        state_ = SessionState::IdleChinese;
    }
}

void ImeSession::set_chinese_mode(bool enabled) {
    reset_composition();
    state_ = enabled ? SessionState::IdleChinese : SessionState::DirectEnglish;
}

std::string ImeSession::composed_partial_prefix() const {
    std::string s;
    for (const auto& ps : partial_stack_) {
        s.append(ps.committed_utf8);
    }
    return s;
}

PreeditView ImeSession::current_preedit_view() const {
    PreeditView view;
    view.chinese_mode = (state_ != SessionState::DirectEnglish);

    if (state_ == SessionState::TempEnglish) {
        view.visible = !temp_english_buf_.empty();
        view.temp_english = true;
        view.segmented_code = temp_english_buf_;
        view.raw_code = temp_english_buf_;
        return view;
    }

    if (state_ != SessionState::Composing || raw_code_.empty()) {
        view.visible = false;
        return view;
    }

    view.visible = true;
    view.selected_prefix = composed_partial_prefix();
    const std::string_view rem = std::string_view(raw_code_).substr(std::min(raw_cursor_, raw_code_.size()));
    view.segmented_code = ShuangpinTable::format_preedit_code(rem);
    view.raw_code = raw_code_;

    const std::size_t ps = config_.page_size;
    if (!candidates_.empty()) {
        view.total_pages = (candidates_.size() + ps - 1) / ps;
        view.page_index = std::min(page_index_, view.total_pages - 1);
        const std::size_t beg = view.page_index * ps;
        const std::size_t end = std::min(beg + ps, candidates_.size());
        view.page_candidates.reserve(end - beg);
        for (std::size_t i = beg; i < end; ++i) {
            const std::size_t slot = i - beg;
            view.page_candidates.push_back(VisibleCandidate{
                .label_index = slot + 1,
                .text = candidates_[i].text,
                .highlighted = (slot == highlight_in_page_),
                .from_user_dict = candidates_[i].from_user_dict,
            });
        }
    }
    return view;
}

void ImeSession::refresh_candidates() {
    candidates_.clear();
    page_index_ = 0;
    highlight_in_page_ = 0;

    if (raw_cursor_ >= raw_code_.size()) {
        return;
    }

    DecodeContext dctx;
    dctx.enable_abbrev = config_.enable_abbrev;
    if (!partial_stack_.empty()) {
        dctx.prev_vocab_id = partial_stack_.back().vocab_id;
        dctx.prev_backoff = partial_stack_.back().backoff;
    }
    candidates_ = decoder_.decode(std::string_view(raw_code_).substr(raw_cursor_), dctx);
}

bool ImeSession::delete_user_candidate_in_page(std::size_t slot_in_page) {
    if (user_dict_ == nullptr || candidates_.empty() || slot_in_page >= config_.page_size) return false;
    const std::size_t global_idx = page_index_ * config_.page_size + slot_in_page;
    if (global_idx >= candidates_.size()) return false;
    const Candidate& cand = candidates_[global_idx];
    if (!cand.from_user_dict) return false;

    const std::string_view span_code =
        std::string_view(raw_code_).substr(raw_cursor_, cand.consumed_raw_len);
    bool removed = user_dict_->remove_entry(span_code, cand.text);
    if (!removed) {
        removed = user_dict_->remove_word_any_code(cand.text);
    }
    if (removed) {
        refresh_candidates();
    }
    return removed;
}

ProcessResult ImeSession::select_page_candidate(std::size_t slot_in_page) {
    ProcessResult res;
    res.handled = true;

    const std::size_t ps = config_.page_size;
    const std::size_t page_beg = page_index_ * ps;
    const std::size_t page_end = std::min(page_beg + ps, candidates_.size());
    if (page_beg >= candidates_.size() || page_beg + slot_in_page >= page_end) {
        // Out-of-page digit is strictly a safe no-op!
        res.preedit = current_preedit_view();
        return res;
    }

    const std::size_t global_idx = page_beg + slot_in_page;
    const Candidate chosen = candidates_[global_idx];
    const std::size_t prev_cursor = raw_cursor_;
    const std::size_t advance = std::max<std::size_t>(1, chosen.consumed_raw_len);
    const std::string_view consumed_code =
        std::string_view(raw_code_).substr(prev_cursor, std::min(advance, raw_code_.size() - prev_cursor));

    // Boost user dictionary whenever user explicitly picked a non-default candidate or confirmed a user entry
    if (user_dict_ != nullptr && (global_idx > 0 || chosen.from_user_dict)) {
        if (chosen.kind == CandidateKind::AbbrevWord) {
            if (chosen.from_user_dict) {
                const std::uint64_t akey = ShuangpinTable::pack_abbrev_key(consumed_code);
                for (const UserDictEntry* ue : user_dict_->lookup_abbreviation(akey, 16)) {
                    if (ue->word == chosen.text) {
                        user_dict_->record_selection(ue->code, chosen.text, /*is_auto_composed=*/false);
                        break;
                    }
                }
            }
        } else {
            user_dict_->record_selection(consumed_code, chosen.text, /*is_auto_composed=*/false);
        }
    }

    partial_stack_.push_back(PartialSelection{
        .committed_utf8 = chosen.text,
        .prev_raw_cursor = prev_cursor,
        .vocab_id = chosen.last_vocab_id,
        .backoff = chosen.last_backoff,
    });
    raw_cursor_ = std::min(raw_code_.size(), prev_cursor + advance);

    // Check if any non-apostrophe letters remain
    while (raw_cursor_ < raw_code_.size() && raw_code_[raw_cursor_] == '\'') {
        ++raw_cursor_;
    }

    if (raw_cursor_ >= raw_code_.size()) {
        // Entire composition finished! Commit full phrase and auto-learn 2..4 char multi-step phrase.
        std::string full_text = composed_partial_prefix();
        if (user_dict_ != nullptr && partial_stack_.size() >= 2) {
            const std::string norm_all = UserDictionary::normalize_code(raw_code_);
            // Only auto-learn when code length is even (2 keys per syllable)
            if ((norm_all.size() & 1u) == 0) {
                user_dict_->record_selection(norm_all, full_text, /*is_auto_composed=*/true);
            }
        }
        reset_composition();
        punct_.notify_non_digit_action();
        res.committed_text = std::move(full_text);
        res.preedit = current_preedit_view();
        return res;
    }

    // Partial selection: keep remaining syllables active with updated Bigram context seed!
    refresh_candidates();
    res.preedit = current_preedit_view();
    return res;
}

ProcessResult ImeSession::process_key(const KeyEvent& ev) {
    ProcessResult res;

    // 1. Global mode toggle: Ctrl+Space, Ctrl+\, ToggleMode, or X11 bare ShiftTap
    const bool is_ctrl_toggle_char =
        (ev.code == KeyCode::Char &&
         (ev.ch == ' ' || ev.ch == '\\') &&
         (ev.mods & kModCtrl) != 0 &&
         (ev.mods & (kModAlt | kModSuper)) == 0);
    if (ev.code == KeyCode::ToggleMode || is_ctrl_toggle_char || ev.code == KeyCode::ShiftTap) {
        res.handled = true;
        res.mode_changed = true;

        if (state_ == SessionState::DirectEnglish) {
            state_ = SessionState::IdleChinese;
            punct_.reset_context();
        } else {
            // If ShiftTap / Toggle while composing or in TempEnglish, commit active buffer & switch to English
            if (state_ == SessionState::TempEnglish && !temp_english_buf_.empty()) {
                res.committed_text = temp_english_buf_;
            } else if (state_ == SessionState::Composing && (!raw_code_.empty() || !partial_stack_.empty())) {
                res.committed_text = composed_partial_prefix() +
                                     raw_code_.substr(std::min(raw_cursor_, raw_code_.size()));
            }
            reset_composition();
            state_ = SessionState::DirectEnglish;
        }
        res.preedit = current_preedit_view();
        return res;
    }

    // 2. DirectEnglish mode: pass through 100% of keys untouched
    if (state_ == SessionState::DirectEnglish) {
        res.handled = false;
        res.preedit = current_preedit_view();
        return res;
    }

    // 3. Ctrl / Alt / Super shortcuts
    if ((ev.mods & (kModAlt | kModSuper)) != 0) {
        if (state_ == SessionState::Composing || state_ == SessionState::TempEnglish) {
            reset_composition();
        }
        punct_.notify_non_digit_action();
        res.handled = false;
        res.preedit = current_preedit_view();
        return res;
    }

    if ((ev.mods & kModCtrl) != 0) {
        if (state_ == SessionState::Composing) {
            if (ev.code == KeyCode::Delete) {
                (void)delete_user_candidate_in_page(highlight_in_page_);
                res.handled = true;
                res.preedit = current_preedit_view();
                return res;
            }
            if (ev.code == KeyCode::Char && ev.ch >= '1' && ev.ch <= '9') {
                (void)delete_user_candidate_in_page(static_cast<std::size_t>(ev.ch - '1'));
                res.handled = true;
                res.preedit = current_preedit_view();
                return res;
            }
        }
        reset_composition();
        res.handled = false;
        res.preedit = current_preedit_view();
        return res;
    }

    // ========================================================================
    // State: TempEnglish (e.g. typing "CentOS7", "C++23", "x86-64", "README.md")
    // ========================================================================
    if (state_ == SessionState::TempEnglish) {
        if (ev.code == KeyCode::Escape) {
            reset_composition();
            res.handled = true;
            res.preedit = current_preedit_view();
            return res;
        }
        if (ev.code == KeyCode::Backspace) {
            res.handled = true;
            if (!temp_english_buf_.empty()) {
                std::size_t cut = temp_english_buf_.size() - 1;
                std::size_t cont = 0;
                while (cut > 0 && cont < 3 &&
                       (static_cast<std::uint8_t>(temp_english_buf_[cut]) & 0xC0u) == 0x80u) {
                    --cut;
                    ++cont;
                }
                temp_english_buf_.erase(cut);
            }
            if (temp_english_buf_.empty()) {
                state_ = SessionState::IdleChinese;
            }
            res.preedit = current_preedit_view();
            return res;
        }
        if (ev.code == KeyCode::Enter || (ev.code == KeyCode::Char && ev.ch == ' ')) {
            res.handled = true;
            res.committed_text = temp_english_buf_;
            reset_composition();
            res.preedit = current_preedit_view();
            return res;
        }
        if (ev.code == KeyCode::Char && ev.ch >= 0x21 && ev.ch <= 0x7E) {
            res.handled = true;
            temp_english_buf_.push_back(ev.ch);
            res.preedit = current_preedit_view();
            return res;
        }
        // Any other navigation key commits temp buffer and passes key through
        res.committed_text = temp_english_buf_;
        reset_composition();
        res.handled = !res.committed_text.empty();
        res.preedit = current_preedit_view();
        return res;
    }

    // ========================================================================
    // State: Composing (Active Shuangpin input)
    // ========================================================================
    if (state_ == SessionState::Composing) {
        switch (ev.code) {
            case KeyCode::Escape: {
                reset_composition();
                res.handled = true;
                res.preedit = current_preedit_view();
                return res;
            }
            case KeyCode::Backspace: {
                res.handled = true;
                // Lossless undo of most recent partial selection before deleting raw letters!
                if (!partial_stack_.empty()) {
                    raw_cursor_ = partial_stack_.back().prev_raw_cursor;
                    partial_stack_.pop_back();
                    refresh_candidates();
                } else if (!raw_code_.empty()) {
                    raw_code_.pop_back();
                    if (raw_code_.empty()) {
                        reset_composition();
                    } else {
                        refresh_candidates();
                    }
                }
                res.preedit = current_preedit_view();
                return res;
            }
            case KeyCode::Enter: {
                // Commit raw typed English letters directly
                res.handled = true;
                res.committed_text = composed_partial_prefix() +
                                     raw_code_.substr(std::min(raw_cursor_, raw_code_.size()));
                reset_composition();
                res.preedit = current_preedit_view();
                return res;
            }
            case KeyCode::PageUp: {
                res.handled = true;
                if (page_index_ > 0) {
                    --page_index_;
                    highlight_in_page_ = 0;
                }
                res.preedit = current_preedit_view();
                return res;
            }
            case KeyCode::PageDown: {
                res.handled = true;
                const std::size_t total_pages =
                    candidates_.empty() ? 0 : (candidates_.size() + config_.page_size - 1) / config_.page_size;
                if (page_index_ + 1 < total_pages) {
                    ++page_index_;
                    highlight_in_page_ = 0;
                }
                res.preedit = current_preedit_view();
                return res;
            }
            case KeyCode::Up: {
                res.handled = true;
                if (highlight_in_page_ > 0) {
                    --highlight_in_page_;
                } else if (page_index_ > 0) {
                    --page_index_;
                    highlight_in_page_ = config_.page_size - 1;
                }
                res.preedit = current_preedit_view();
                return res;
            }
            case KeyCode::Down: {
                res.handled = true;
                const std::size_t page_beg = page_index_ * config_.page_size;
                const std::size_t page_cnt =
                    (page_beg < candidates_.size())
                        ? std::min(config_.page_size, candidates_.size() - page_beg)
                        : 0;
                const std::size_t total_pages =
                    candidates_.empty() ? 0 : (candidates_.size() + config_.page_size - 1) / config_.page_size;
                if (highlight_in_page_ + 1 < page_cnt) {
                    ++highlight_in_page_;
                } else if (page_index_ + 1 < total_pages) {
                    ++page_index_;
                    highlight_in_page_ = 0;
                }
                res.preedit = current_preedit_view();
                return res;
            }
            case KeyCode::Left:
            case KeyCode::Right:
            case KeyCode::Home:
            case KeyCode::End:
            case KeyCode::Tab:
            case KeyCode::Delete: {
                res.handled = true;
                res.preedit = current_preedit_view();
                return res;
            }
            case KeyCode::Char:
                break;
            default:
                break;
        }

        // Character handling in Composing state
        const char c = ev.ch;
        if (c >= 'a' && c <= 'z') {
            res.handled = true;
            if (raw_code_.size() < 64) {
                raw_code_.push_back(c);
                refresh_candidates();
            }
            res.preedit = current_preedit_view();
            return res;
        }

        if (c >= 'A' && c <= 'Z') {
            // Transition mid-composition into TempEnglish without dropping typed letters
            res.handled = true;
            temp_english_buf_ = composed_partial_prefix() +
                                raw_code_.substr(std::min(raw_cursor_, raw_code_.size()));
            temp_english_buf_.push_back(c);
            raw_code_.clear();
            raw_cursor_ = 0;
            partial_stack_.clear();
            candidates_.clear();
            state_ = SessionState::TempEnglish;
            res.preedit = current_preedit_view();
            return res;
        }

        if (c == '\'') {
            // Explicit syllable separator; collapse consecutive ''
            res.handled = true;
            if (!raw_code_.empty() && raw_code_.back() != '\'' && raw_code_.size() < 64) {
                raw_code_.push_back('\'');
                refresh_candidates();
            }
            res.preedit = current_preedit_view();
            return res;
        }

        if (c == ' ') {
            if (candidates_.empty()) {
                res.handled = true;
                res.committed_text = composed_partial_prefix() +
                                     raw_code_.substr(std::min(raw_cursor_, raw_code_.size()));
                reset_composition();
                res.preedit = current_preedit_view();
                return res;
            }
            return select_page_candidate(highlight_in_page_);
        }

        if (c == '0') {
            // Out-of-range digit '0' in Composing is a safe no-op
            res.handled = true;
            res.preedit = current_preedit_view();
            return res;
        }

        if (c >= '1' && c <= '9') {
            return select_page_candidate(static_cast<std::size_t>(c - '1'));
        }

        // PageUp / PageDown keys in Composing: '-', '[', '=', ']'
        if (c == '-' || c == '[') {
            res.handled = true;
            if (page_index_ > 0) {
                --page_index_;
                highlight_in_page_ = 0;
            }
            res.preedit = current_preedit_view();
            return res;
        }
        if (c == '=' || c == ']') {
            res.handled = true;
            const std::size_t total_pages =
                candidates_.empty() ? 0 : (candidates_.size() + config_.page_size - 1) / config_.page_size;
            if (page_index_ + 1 < total_pages) {
                ++page_index_;
                highlight_in_page_ = 0;
            }
            res.preedit = current_preedit_view();
            return res;
        }

        // Punctuation or symbol pressed while composing: commit active/top candidate (preserving any unconsumed tail) + symbol!
        auto build_punct_auto_commit = [&]() -> std::string {
            std::string committed = composed_partial_prefix();
            const std::size_t safe_cursor = std::min(raw_cursor_, raw_code_.size());
            const std::size_t rem_len = raw_code_.size() - safe_cursor;
            if (!candidates_.empty()) {
                const std::size_t hi_idx = page_index_ * config_.page_size + highlight_in_page_;
                const Candidate* best = nullptr;
                if ((page_index_ > 0 || highlight_in_page_ > 0) && hi_idx < candidates_.size()) {
                    best = &candidates_[hi_idx];
                } else {
                    best = &candidates_[0];
                    for (const auto& cand : candidates_) {
                        if (cand.consumed_raw_len >= rem_len) {
                            best = &cand;
                            break;
                        }
                    }
                }
                committed.append(best->text);
                if (best->consumed_raw_len < rem_len) {
                    committed.append(raw_code_.substr(safe_cursor + best->consumed_raw_len));
                }
            } else {
                committed.append(raw_code_.substr(safe_cursor));
            }
            return committed;
        };

        punct_.notify_non_digit_action();
        if (const auto mapped = punct_.translate(c, config_.full_width_punctuation); mapped.has_value()) {
            res.handled = true;
            std::string committed = build_punct_auto_commit();
            committed.append(*mapped);
            reset_composition();
            res.committed_text = std::move(committed);
            res.preedit = current_preedit_view();
            return res;
        }

        // Unmapped symbol while composing: commit active/top candidate (plus unconsumed tail) + literal symbol
        res.handled = true;
        std::string committed = build_punct_auto_commit();
        committed.push_back(c);
        reset_composition();
        res.committed_text = std::move(committed);
        res.preedit = current_preedit_view();
        return res;
    }

    // ========================================================================
    // State: IdleChinese
    // ========================================================================
    if (ev.code == KeyCode::Escape && config_.pty_esc_switches_to_english) {
        state_ = SessionState::DirectEnglish;
        punct_.notify_non_digit_action();
        res.handled = false;
        res.mode_changed = true;
        res.preedit = current_preedit_view();
        return res;
    }

    if (ev.code != KeyCode::Char) {
        // Navigation, Enter, Backspace, Tab, etc. clear last_was_ascii_digit tracking
        punct_.notify_non_digit_action();
        res.handled = false;
        res.preedit = current_preedit_view();
        return res;
    }

    const char c = ev.ch;
    if (c >= 'a' && c <= 'z') {
        punct_.notify_non_digit_action();
        state_ = SessionState::Composing;
        raw_code_.assign(1, c);
        raw_cursor_ = 0;
        refresh_candidates();
        res.handled = true;
        res.preedit = current_preedit_view();
        return res;
    }

    if (c >= 'A' && c <= 'Z') {
        punct_.notify_non_digit_action();
        state_ = SessionState::TempEnglish;
        temp_english_buf_.assign(1, c);
        res.handled = true;
        res.preedit = current_preedit_view();
        return res;
    }

    if (c >= '0' && c <= '9') {
        // Pass through digit untouched AND track `last_was_ascii_digit` so "3.14" / "12:30" works!
        punct_.notify_ascii_digit_output();
        res.handled = false;
        res.preedit = current_preedit_view();
        return res;
    }

    if (c == ' ') {
        punct_.notify_non_digit_action();
        res.handled = false;
        res.preedit = current_preedit_view();
        return res;
    }

    if (const auto mapped = punct_.translate(c, config_.full_width_punctuation); mapped.has_value()) {
        res.handled = true;
        res.committed_text = *mapped;
        res.preedit = current_preedit_view();
        return res;
    }

    res.handled = false;
    res.preedit = current_preedit_view();
    return res;
}

} // namespace flypy
