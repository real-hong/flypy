#include "frontend/pty/pty_shell.hpp"
#include "core/platform_nosudo.hpp"
#include "core/utf8.hpp"

#include <algorithm>
#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

namespace flypy {

namespace {

volatile std::sig_atomic_t g_pty_sigwinch = 0;
volatile std::sig_atomic_t g_pty_term_sig = 0;
volatile std::sig_atomic_t g_pty_sig_write_fd = -1;

void handle_pty_signal(int sig) noexcept {
    const int saved_errno = errno;
    if (sig == SIGWINCH) {
        g_pty_sigwinch = 1;
    } else {
        g_pty_term_sig = sig;
    }
    const int wfd = g_pty_sig_write_fd;
    if (wfd >= 0) {
        const char wake = '!';
        (void)::write(wfd, &wake, 1);
    }
    errno = saved_errno;
}

[[nodiscard]] bool is_decstbm_params(std::string_view params) noexcept {
    for (char c : params) {
        if ((c < '0' || c > '9') && c != ';') {
            return false;
        }
    }
    return true;
}

struct ParsedCsiModEvent {
    std::uint8_t mods = static_cast<std::uint8_t>(kModNone);
    bool caps_lock = false;
    bool has_hyper_or_meta = false;
    int event_type = 1; // 1 = press, 2 = repeat, 3 = release (Kitty keyboard protocol)
};

[[nodiscard]] ParsedCsiModEvent decode_csi_mod_field(std::string_view mod_field) noexcept {
    ParsedCsiModEvent out{};
    if (mod_field.empty()) return out;

    const auto colon = mod_field.find(':');
    const std::string_view mod_part = (colon == std::string_view::npos) ? mod_field : mod_field.substr(0, colon);
    const std::string_view ev_part = (colon == std::string_view::npos) ? std::string_view{} : mod_field.substr(colon + 1);

    if (!ev_part.empty()) {
        const long ev = std::strtol(std::string(ev_part).c_str(), nullptr, 10);
        if (ev >= 1 && ev <= 3) {
            out.event_type = static_cast<int>(ev);
        }
    }
    if (!mod_part.empty()) {
        const long mp = std::strtol(std::string(mod_part).c_str(), nullptr, 10);
        if (mp > 1 && mp <= 512) {
            const int bits = static_cast<int>(mp - 1);
            if ((bits & 1) != 0) out.mods |= kModShift;
            if ((bits & 2) != 0) out.mods |= kModAlt;
            if ((bits & 4) != 0) out.mods |= kModCtrl;
            if ((bits & 8) != 0) out.mods |= kModSuper;
            if ((bits & (16 | 32)) != 0) out.has_hyper_or_meta = true;
            if ((bits & 64) != 0) out.caps_lock = true;
            // bit 7 (128) is NumLock in Kitty keyboard protocol — masked out intentionally!
        }
    }
    return out;
}

[[nodiscard]] ParsedCsiModEvent parse_csi_cursor_mod_event(std::string_view params) noexcept {
    const auto semi = params.find(';');
    if (semi == std::string_view::npos) return {};
    const std::string_view rest = params.substr(semi + 1);
    const auto semi2 = rest.find(';');
    return decode_csi_mod_field(semi2 == std::string_view::npos ? rest : rest.substr(0, semi2));
}

[[nodiscard]] bool is_safe_burst_paste_chunk(std::string_view chunk) noexcept {
    if (chunk.size() < 4) return false;
    for (char c : chunk) {
        const auto uc = static_cast<std::uint8_t>(c);
        if (uc == 0x1Bu || uc == 0x00u || uc == 0x1Cu || uc == 0x7Fu) return false;
        if (uc < 0x20u && c != '\r' && c != '\n' && c != '\t') return false;
    }
    return true;
}

void compact_out_buffer(std::string& buf, std::size_t& off) {
    if (off == 0) return;
    if (off >= buf.size()) {
        buf.clear();
        off = 0;
    } else if (off >= 16384) {
        buf.erase(0, off);
        off = 0;
    }
}

} // namespace

std::expected<PtyMasterSlave, std::string> allocate_pty_nosudo() {
    const int master_fd = ::open("/dev/ptmx", O_RDWR | O_NOCTTY | O_CLOEXEC | O_NONBLOCK);
    if (master_fd < 0) {
        return std::unexpected("open(/dev/ptmx) failed: " + std::string(std::strerror(errno)));
    }

    int unlock = 0;
    if (::ioctl(master_fd, TIOCSPTLCK, &unlock) != 0) {
        const int err = errno;
        ::close(master_fd);
        return std::unexpected("ioctl(TIOCSPTLCK) failed: " + std::string(std::strerror(err)));
    }

    unsigned int ptn = 0;
    if (::ioctl(master_fd, TIOCGPTN, &ptn) != 0) {
        const int err = errno;
        ::close(master_fd);
        return std::unexpected("ioctl(TIOCGPTN) failed: " + std::string(std::strerror(err)));
    }

    PtyMasterSlave res;
    res.master_fd = master_fd;
    res.slave_path = "/dev/pts/" + std::to_string(ptn);
    return res;
}

PtyShell::PtyShell(const SystemDictionary& sys_dict,
                   UserDictionary& user_dict,
                   ImeConfig config)
    : sys_dict_(sys_dict),
      user_dict_(user_dict),
      config_(std::move(config)),
      session_(sys_dict, &user_dict, config_) {}

void PtyShell::queue_to_child(std::string_view bytes) {
    if (!bytes.empty()) {
        to_child_buf_.append(bytes);
    }
}

void PtyShell::queue_to_stdout(std::string_view bytes) {
    if (!bytes.empty()) {
        to_stdout_buf_.append(bytes);
    }
}

void PtyShell::update_window_size(int master_fd, int outer_in_fd, int outer_out_fd, bool reserve_row) {
    struct winsize ws{};
    if (::ioctl(outer_in_fd, TIOCGWINSZ, &ws) != 0 || ws.ws_row == 0 || ws.ws_col == 0) {
        if (::ioctl(outer_out_fd, TIOCGWINSZ, &ws) != 0 || ws.ws_row == 0 || ws.ws_col == 0) {
            ws.ws_row = 24;
            ws.ws_col = 80;
        }
    }

    real_rows_ = std::max<int>(2, ws.ws_row);
    real_cols_ = std::max<int>(4, ws.ws_col);
    reserve_row_ = reserve_row && (real_rows_ >= 3);
    child_rows_ = reserve_row_ ? (real_rows_ - 1) : real_rows_;

    struct winsize child_ws = ws;
    child_ws.ws_row = static_cast<unsigned short>(child_rows_);
    child_ws.ws_col = static_cast<unsigned short>(real_cols_);
    if (master_fd >= 0) {
        (void)::ioctl(master_fd, TIOCSWINSZ, &child_ws);
    }
}

void PtyShell::append_clamped_decstbm(std::string_view csi_params) {
    if (!reserve_row_) {
        queue_to_stdout("\x1b[");
        queue_to_stdout(csi_params);
        queue_to_stdout("r");
        return;
    }

    long top = 1;
    long bot = child_rows_;
    if (!csi_params.empty()) {
        const auto semi = csi_params.find(';');
        const std::string_view p1 = (semi == std::string_view::npos) ? csi_params : csi_params.substr(0, semi);
        const std::string_view p2 = (semi == std::string_view::npos) ? std::string_view{} : csi_params.substr(semi + 1);
        if (!p1.empty()) {
            const long v1 = std::strtol(std::string(p1).c_str(), nullptr, 10);
            if (v1 > 0) top = v1;
        }
        if (semi != std::string_view::npos && !p2.empty()) {
            const long v2 = std::strtol(std::string(p2).c_str(), nullptr, 10);
            if (v2 > 0) bot = v2;
        }
    }
    const long max_bot = static_cast<long>(child_rows_);
    top = std::clamp<long>(top, 1L, max_bot);
    bot = std::clamp<long>(bot, top, max_bot);

    queue_to_stdout("\x1b[" + std::to_string(top) + ";" + std::to_string(bot) + "r");
}

void PtyShell::render_status_bar_to_buf() {
    if (!reserve_row_) {
        status_bar_dirty_ = false;
        return;
    }

    const PreeditView view = session_.current_preedit_view();
    std::string plain;
    plain.reserve(128);
    if (!view.chinese_mode) {
        plain = " [鹤|英] 直通模式 (Ctrl+Space 切换中文)";
    } else if (!view.visible) {
        plain = " [鹤|中] 小鹤双拼就绪 (Ctrl+Space 切英文)";
    } else if (view.temp_english) {
        plain = " [鹤|临英] " + view.segmented_code + "  (Space/Enter 上屏)";
    } else {
        plain = " [鹤|中] " + view.selected_prefix + view.segmented_code + " |";
        for (const auto& c : view.page_candidates) {
            plain.push_back(' ');
            if (c.highlighted) plain.push_back('[');
            plain.append(std::to_string(c.label_index));
            plain.push_back('.');
            plain.append(c.text);
            if (c.highlighted) plain.push_back(']');
        }
        if (view.total_pages > 1) {
            plain.append(" (" + std::to_string(view.page_index + 1) + "/" +
                         std::to_string(view.total_pages) + ")");
        }
    }

    // Strictly clamp display width <= real_cols_ - 1 so column `real_cols_` NEVER triggers pending wrap!
    // Paint full-row background via BCE (`\x1b[2K` + `<clipped>` + `\x1b[K`) with zero trailing `' '` spaces,
    // preventing reflowing terminals (Kitty / VTE / WezTerm / Alacritty) from soft-wrapping padding spaces
    // or setting line-continuation flags during horizontal resizes.
    const int max_w = std::max(1, real_cols_ - 1);
    const std::string_view clipped = utf8::truncate_to_cols(plain, max_w);
    const int clipped_cols = utf8::display_width(clipped);

    // Use DEC DECSC (\x1b7) + disable Origin Mode (\x1b[?6l) & autowrap (\x1b[?7l) + CUP 9999;1H
    // (clamped by terminal to its live bottom row at parse time) + BCE paint + DECRC (\x1b8).
    std::string seq;
    seq.reserve(clipped.size() + 64);
    seq.append("\x1b" "7\x1b[?6l\x1b[?7l\x1b[9999;1H\x1b[0m\x1b[48;5;236;38;5;254m\x1b[2K");
    seq.append(clipped);
    seq.append("\x1b[K\x1b[0m\x1b" "8");

    queue_to_stdout(seq);
    last_painted_status_row_ = real_rows_;
    last_painted_status_cols_ = clipped_cols;
    cols_at_last_paint_ = real_cols_;
    min_cols_since_paint_ = real_cols_;
    status_bar_dirty_ = false;
}

void PtyShell::complete_post_alt_restore() {
    if (!pending_post_alt_restore_) return;
    pending_post_alt_restore_ = false;
    post_alt_restore_since_ms_ = 0;
    if (reserve_row_) {
        if (alt_screen_resized_) {
            pending_primary_below_clear_ = true;
            pending_primary_shrink_to_unreserved_ = false;
        } else {
            pending_decstbm_refresh_ = true;
        }
        status_bar_dirty_ = true;
    } else {
        pending_decstbm_reset_ = true;
    }
    alt_screen_resized_ = false;
    alt_screen_used_47_ = false;
}

void PtyShell::flush_pending_resize_sequences() {
    if (pending_enable_bracketed_paste_) {
        queue_to_stdout("\x1b[?2004h");
        pending_enable_bracketed_paste_ = false;
    }
    if (pending_primary_below_clear_) {
        if (reserve_row_) {
            // Compute how many bottom rows `k_rows` the last-painted status bar could have soft-wrapped
            // across if terminal width narrowed below `last_painted_status_cols_`.
            int k_rows = 1;
            if (last_painted_status_cols_ > 0 && min_cols_since_paint_ > 0 &&
                (cols_at_last_paint_ == 0 || min_cols_since_paint_ < cols_at_last_paint_) &&
                last_painted_status_cols_ > min_cols_since_paint_) {
                const int eff_cols = std::max(1, min_cols_since_paint_);
                const int wrapped = (last_painted_status_cols_ + eff_cols - 1) / eff_cols;
                k_rows = std::clamp(wrapped, 1, std::max(1, real_rows_ - 1));
            }
            // Reset DECSTBM temporarily so CUD/CUU are unclamped, clamp cursor row to <= real_rows_ - k_rows
            // via exact identity `min(y, real_rows - k) == up_k(down_k(y))`, erase any reflowed/stranded
            // old status bar rows strictly below the child cursor (`cy + 1 .. real_rows_`), then apply
            // new `1..child_rows_` DECSTBM and restore child cursor/SGR/DECOM/DECAWM.
            const std::string k_str = std::to_string(k_rows);
            queue_to_stdout("\x1b" "7\x1b[r\x1b" "8\x1b[" + k_str + "B\x1b[" + k_str +
                            "A\x1b" "7\x1b[1B\r\x1b[0m\x1b[J\x1b[1;" +
                            std::to_string(child_rows_) + "r\x1b" "8");
        } else if (pending_primary_shrink_to_unreserved_) {
            // Transitioned from >= 3 rows (reserved status bar on bottom row) down to 2 rows:
            // clamp cursor onto row 1 so `\x1b[1B\r\x1b[0m\x1b[J` strictly erases row 2 (the old status bar)
            // without erasing the cursor's own row, and leave DECSTBM reset to full screen `1..2`.
            queue_to_stdout("\x1b" "7\x1b[r\x1b" "8\x1b[1A\x1b" "7\x1b[1B\r\x1b[0m\x1b[J\x1b" "8");
        } else {
            queue_to_stdout("\x1b" "7\x1b[r\x1b" "8");
        }
        pending_primary_below_clear_ = false;
        pending_primary_cursor_clamp_ = false;
        pending_primary_shrink_to_unreserved_ = false;
        pending_decstbm_refresh_ = false;
        pending_decstbm_reset_ = false;
        last_painted_status_row_ = 0;
        last_painted_status_cols_ = 0;
        cols_at_last_paint_ = 0;
        min_cols_since_paint_ = real_cols_;
    }
    if (pending_primary_cursor_clamp_) {
        if (reserve_row_) {
            // Clamp restored primary cursor into `1..child_rows_` WITHOUT `\x1b[J` so multi-line prompts
            // or content below the saved cursor on `main_linebuf` are preserved intact on `?1049l`!
            queue_to_stdout("\x1b" "7\x1b[r\x1b" "8\x1b[1B\x1b[1A\x1b" "7\x1b[1;" +
                            std::to_string(child_rows_) + "r\x1b" "8");
        } else {
            queue_to_stdout("\x1b" "7\x1b[r\x1b" "8");
        }
        pending_primary_cursor_clamp_ = false;
        pending_decstbm_refresh_ = false;
        pending_decstbm_reset_ = false;
    }
    if (pending_alt_clear_row_ > 0) {
        queue_to_stdout("\x1b" "7\x1b[?6l\x1b[" + std::to_string(pending_alt_clear_row_) +
                        ";1H\x1b[0m\x1b[2K\x1b" "8");
        pending_alt_clear_row_ = 0;
        last_painted_status_row_ = 0;
    }
    if (pending_decstbm_reset_) {
        queue_to_stdout("\x1b" "7\x1b[r\x1b" "8");
        pending_decstbm_reset_ = false;
    }
    if (pending_decstbm_refresh_ && reserve_row_) {
        queue_to_stdout("\x1b" "7\x1b[1;" + std::to_string(child_rows_) + "r\x1b" "8");
        pending_decstbm_refresh_ = false;
    }
}

void PtyShell::filter_child_output(std::string_view chunk, bool reserve_row) {
    for (std::size_t i = 0; i < chunk.size(); ++i) {
        const char ch = chunk[i];
        const auto uch = static_cast<std::uint8_t>(ch);

        if (child_state_ == ChildStreamState::Ground) {
            bool utf8_cont_consumed = false;
            if (child_utf8_rem_ > 0) {
                if ((uch & 0xC0u) == 0x80u) {
                    queue_to_stdout(std::string_view(&ch, 1));
                    --child_utf8_rem_;
                    utf8_cont_consumed = true;
                } else {
                    // Truncated/ill-formed UTF-8 sequence ended before `ch`: reset and reprocess `ch` normally!
                    child_utf8_rem_ = 0;
                }
            }
            if (!utf8_cont_consumed) {
                if (uch == 0x1Bu) {
                    child_state_ = ChildStreamState::Esc;
                } else {
                    if (pending_post_alt_restore_) {
                        complete_post_alt_restore();
                        flush_pending_resize_sequences();
                        if (reserve_row && status_bar_dirty_) {
                            render_status_bar_to_buf();
                        }
                    }
                    queue_to_stdout(std::string_view(&ch, 1));
                    if (uch >= 0xC2u && uch <= 0xDFu) child_utf8_rem_ = 1;
                    else if (uch >= 0xE0u && uch <= 0xEFu) child_utf8_rem_ = 2;
                    else if (uch >= 0xF0u && uch <= 0xF4u) child_utf8_rem_ = 3;
                }
            }
        } else if (child_state_ == ChildStreamState::Esc) {
            if (ch == '[') {
                child_state_ = ChildStreamState::Csi;
                child_csi_buf_.clear();
            } else if (ch == ']') {
                queue_to_stdout("\x1b]");
                child_state_ = ChildStreamState::Osc;
                child_str_len_ = 0;
            } else if (ch == 'P' || ch == '_' || ch == '^' || ch == 'X') {
                queue_to_stdout("\x1b");
                queue_to_stdout(std::string_view(&ch, 1));
                child_state_ = ChildStreamState::Dcs;
                child_str_len_ = 0;
            } else if (uch == 0x1Bu) {
                // Consecutive ESC: flush prior lone ESC and stay in Esc state for the new one
                queue_to_stdout("\x1b");
            } else if (uch >= 0x20u && uch <= 0x2Fu) {
                // ISO-2022 multi-byte ESC sequence with intermediates (e.g. "\x1b(B")
                child_esc_buf_.assign(1, ch);
                child_state_ = ChildStreamState::EscIntermediate;
            } else {
                queue_to_stdout("\x1b");
                queue_to_stdout(std::string_view(&ch, 1));
                if (ch == '8' && pending_post_alt_restore_) {
                    // Child finished `rmcup` (`\x1b[?47l\x1b8`): primary DECSC cursor is now restored!
                    complete_post_alt_restore();
                } else if (ch == 'c') { // RIS full terminal reset
                    child_in_alt_screen_ = false;
                    alt_screen_resized_ = false;
                    alt_screen_used_47_ = false;
                    child_wants_bracketed_paste_ = false;
                    child_pushed_kitty_kbd_ = false;
                    child_set_kitty_kbd_ = false;
                    pending_post_alt_restore_ = false;
                    post_alt_restore_since_ms_ = 0;
                    last_painted_status_row_ = 0;
                    last_painted_status_cols_ = 0;
                    cols_at_last_paint_ = 0;
                    if (maintain_outer_bracketed_paste_) {
                        queue_to_stdout("\x1b[?2004h");
                    }
                    if (reserve_row) {
                        queue_to_stdout("\x1b[1;" + std::to_string(child_rows_) + "r");
                        status_bar_dirty_ = true;
                    }
                }
                child_state_ = ChildStreamState::Ground;
            }
        } else if (child_state_ == ChildStreamState::EscIntermediate) {
            if (uch == 0x1Bu) {
                queue_to_stdout("\x1b");
                queue_to_stdout(child_esc_buf_);
                child_esc_buf_.clear();
                child_state_ = ChildStreamState::Esc;
            } else if (uch == 0x18u || uch == 0x1Au || uch >= 0x80u) {
                queue_to_stdout("\x1b");
                queue_to_stdout(child_esc_buf_);
                queue_to_stdout(std::string_view(&ch, 1));
                child_esc_buf_.clear();
                child_state_ = ChildStreamState::Ground;
                if (uch >= 0xC2u && uch <= 0xDFu) child_utf8_rem_ = 1;
                else if (uch >= 0xE0u && uch <= 0xEFu) child_utf8_rem_ = 2;
                else if (uch >= 0xF0u && uch <= 0xF4u) child_utf8_rem_ = 3;
            } else if (uch >= 0x20u && uch <= 0x2Fu && child_esc_buf_.size() < 8) {
                child_esc_buf_.push_back(ch);
            } else {
                queue_to_stdout("\x1b");
                queue_to_stdout(child_esc_buf_);
                queue_to_stdout(std::string_view(&ch, 1));
                child_esc_buf_.clear();
                child_state_ = ChildStreamState::Ground;
            }
        } else if (child_state_ == ChildStreamState::Csi) {
            if (uch == 0x1Bu) {
                // Aborted incomplete CSI immediately followed by a new ESC sequence (e.g. `\x1b[12\x1b[r`)
                queue_to_stdout("\x1b[");
                queue_to_stdout(child_csi_buf_);
                child_csi_buf_.clear();
                child_state_ = ChildStreamState::Esc;
            } else if (uch >= 0x40u && uch <= 0x7Eu) {
                // Final CSI byte reached!
                if (ch == 'r' && is_decstbm_params(child_csi_buf_)) {
                    // Inline rewrite genuine DECSTBM (\x1b[top;botr) without touching XTRESTORE (\x1b[?Pm r) or DECCARA!
                    append_clamped_decstbm(child_csi_buf_);
                } else {
                    bool saw_alt_1049 = false;
                    bool saw_alt_47_or_1047 = false;
                    bool saw_1048 = false;
                    bool saw_2004 = false;
                    if ((ch == 'h' || ch == 'l') && child_csi_buf_.starts_with("?")) {
                        std::string_view rem(child_csi_buf_.data() + 1, child_csi_buf_.size() - 1);
                        if (is_decstbm_params(rem)) {
                            while (!rem.empty()) {
                                const auto semi = rem.find(';');
                                const std::string_view tok = (semi == std::string_view::npos) ? rem : rem.substr(0, semi);
                                if (tok == "2004") {
                                    saw_2004 = true;
                                    child_wants_bracketed_paste_ = (ch == 'h');
                                } else if (tok == "1049") {
                                    saw_alt_1049 = true;
                                } else if (tok == "47" || tok == "1047") {
                                    saw_alt_47_or_1047 = true;
                                } else if (tok == "1048") {
                                    saw_1048 = true;
                                }
                                if (semi == std::string_view::npos) break;
                                rem.remove_prefix(semi + 1);
                            }
                        }
                    }
                    const bool saw_alt_screen_mode = saw_alt_1049 || saw_alt_47_or_1047;

                    // Erase primary-screen bottom status bar BEFORE switching into `?1049h` (which saves cursor
                    // internally without touching a preceding child `\x1b7`), so resizes while inside vim/less/htop
                    // never reflow a background status bar in `main_linebuf`. (For legacy `?47h`/`?1047h`, skip
                    // pre-entry `\x1b7..\x1b8` so `smcup=\E7\E[?47h` primary DECSC is never clobbered!)
                    if (saw_alt_1049 && ch == 'h' && !child_in_alt_screen_ && reserve_row) {
                        queue_to_stdout("\x1b" "7\x1b[?6l\x1b[9999;1H\x1b[0m\x1b[2K\x1b" "8");
                        last_painted_status_row_ = 0;
                        last_painted_status_cols_ = 0;
                        cols_at_last_paint_ = 0;
                    }

                    queue_to_stdout("\x1b[");
                    queue_to_stdout(child_csi_buf_);
                    queue_to_stdout(std::string_view(&ch, 1));

                    // Keep outer terminal Bracketed Paste (`?2004h`) enabled even when a child TUI turns off
                    // its own `?2004l` on exit, so pasting in shells like CentOS 7 bash 4.2 stays protected!
                    if (saw_2004 && ch == 'l' && maintain_outer_bracketed_paste_) {
                        queue_to_stdout("\x1b[?2004h");
                    }

                    if (ch == 'J') {
                        // \x1b[J, \x1b[0J, \x1b[2J, \x1b[3J erase display (including bottom row!)
                        if (child_csi_buf_.empty() || child_csi_buf_ == "0" ||
                            child_csi_buf_ == "2" || child_csi_buf_ == "3") {
                            status_bar_dirty_ = true;
                        }
                    } else if (saw_alt_screen_mode) {
                        const bool was_in_alt = child_in_alt_screen_;
                        child_in_alt_screen_ = (ch == 'h');
                        pending_alt_clear_row_ = 0;
                        last_painted_status_row_ = 0;
                        last_painted_status_cols_ = 0;
                        cols_at_last_paint_ = 0;
                        if (ch == 'h') {
                            if (!was_in_alt) {
                                alt_screen_resized_ = false;
                                alt_screen_used_47_ = !saw_alt_1049;
                            }
                            pending_post_alt_restore_ = false;
                            post_alt_restore_since_ms_ = 0;
                            pending_primary_below_clear_ = false;
                            pending_primary_cursor_clamp_ = false;
                            pending_primary_shrink_to_unreserved_ = false;
                            if (reserve_row) {
                                queue_to_stdout("\x1b" "7\x1b[1;" + std::to_string(child_rows_) + "r\x1b" "8");
                                status_bar_dirty_ = true;
                            }
                        } else {
                            // Exiting alt-screen (`ch == 'l'`):
                            if (saw_alt_1049 || saw_1048) {
                                // `?1049l` (or `?47;1048l`) already restored the primary cursor!
                                pending_post_alt_restore_ = false;
                                post_alt_restore_since_ms_ = 0;
                                if (reserve_row) {
                                    if (!alt_screen_resized_) {
                                        // Zero resize occurred inside alt-screen: re-apply DECSTBM wrapped in
                                        // DECSC/DECRC without `\x1b[J` so all primary lines below cursor stay intact!
                                        queue_to_stdout("\x1b" "7\x1b[1;" + std::to_string(child_rows_) + "r\x1b" "8");
                                    } else if (!alt_screen_used_47_) {
                                        // Resized inside `?1049h` (primary status bar was already pre-cleared on entry):
                                        // clamp restored primary cursor into `1..child_rows_` WITHOUT `\x1b[J`!
                                        pending_primary_cursor_clamp_ = true;
                                    } else {
                                        // Resized inside legacy `?47;1048`: clamp cursor and sweep old primary status bar
                                        pending_primary_below_clear_ = true;
                                        pending_primary_shrink_to_unreserved_ = false;
                                    }
                                    status_bar_dirty_ = true;
                                } else {
                                    pending_decstbm_reset_ = true;
                                }
                                alt_screen_resized_ = false;
                                alt_screen_used_47_ = false;
                            } else if (reserve_row) {
                                // `?47l` / `?1047l` without `1048`: defer primary `\x1b7..\x1b8` until after
                                // child's trailing `\x1b8` / `\x1b[?1048l` (`rmcup=\E[2J\E[?47l\E8`)!
                                pending_post_alt_restore_ = true;
                                post_alt_restore_since_ms_ = monotonic_ms();
                            } else {
                                pending_decstbm_reset_ = true;
                                alt_screen_resized_ = false;
                                alt_screen_used_47_ = false;
                            }
                        }
                    } else if (saw_1048 && ch == 'l' && pending_post_alt_restore_) {
                        complete_post_alt_restore();
                    } else if (ch == 'u' && !child_csi_buf_.empty()) {
                        // Track child Kitty keyboard protocol activation (`\x1b[=5u`, `\x1b[>1u`, `\x1b[<u`)
                        const char p0 = child_csi_buf_.front();
                        if (p0 == '>') {
                            child_pushed_kitty_kbd_ = true;
                        } else if (p0 == '<') {
                            child_pushed_kitty_kbd_ = false;
                            child_set_kitty_kbd_ = false;
                        } else if (p0 == '=') {
                            child_set_kitty_kbd_ =
                                (child_csi_buf_ != "=0" && !child_csi_buf_.starts_with("=0;"));
                        }
                    }
                }
                child_csi_buf_.clear();
                child_state_ = ChildStreamState::Ground;
            } else if (uch == 0x18u || uch == 0x1Au || uch >= 0x80u) {
                // ECMA-48 CAN/SUB or non-ASCII byte aborts incomplete CSI sequence immediately
                queue_to_stdout("\x1b[");
                queue_to_stdout(child_csi_buf_);
                queue_to_stdout(std::string_view(&ch, 1));
                child_csi_buf_.clear();
                child_state_ = ChildStreamState::Ground;
                if (uch >= 0xC2u && uch <= 0xDFu) child_utf8_rem_ = 1;
                else if (uch >= 0xE0u && uch <= 0xEFu) child_utf8_rem_ = 2;
                else if (uch >= 0xF0u && uch <= 0xF4u) child_utf8_rem_ = 3;
            } else if (uch < 0x20u) {
                // DEC STD 070 / VT100: C0 controls (other than ESC/CAN/SUB) execute out-of-band inside CSI
                queue_to_stdout(std::string_view(&ch, 1));
            } else {
                if (child_csi_buf_.size() < 64) {
                    child_csi_buf_.push_back(ch);
                } else {
                    // Malformed overly long CSI — flush raw
                    queue_to_stdout("\x1b[");
                    queue_to_stdout(child_csi_buf_);
                    queue_to_stdout(std::string_view(&ch, 1));
                    child_csi_buf_.clear();
                    child_state_ = ChildStreamState::Ground;
                }
            }
        } else if (child_state_ == ChildStreamState::Osc) {
            queue_to_stdout(std::string_view(&ch, 1));
            ++child_str_len_;
            if (uch == 0x07u || child_str_len_ >= 16384) { // BEL terminates OSC (bounded cap prevents permanent wedge)
                child_state_ = ChildStreamState::Ground;
            } else if (uch == 0x1Bu) {
                child_state_ = ChildStreamState::OscEsc;
            }
        } else if (child_state_ == ChildStreamState::OscEsc) {
            queue_to_stdout(std::string_view(&ch, 1));
            child_state_ = ChildStreamState::Ground;
        } else if (child_state_ == ChildStreamState::Dcs) {
            queue_to_stdout(std::string_view(&ch, 1));
            ++child_str_len_;
            if (uch == 0x1Bu) {
                child_state_ = ChildStreamState::DcsEsc;
            } else if (uch == 0x07u || child_str_len_ >= 16384) {
                child_state_ = ChildStreamState::Ground;
            }
        } else if (child_state_ == ChildStreamState::DcsEsc) {
            queue_to_stdout(std::string_view(&ch, 1));
            if (ch == '\\' || child_str_len_ >= 16384) {
                child_state_ = ChildStreamState::Ground;
            } else if (uch != 0x1Bu) {
                child_state_ = ChildStreamState::Dcs;
            }
        }

        if (!pending_post_alt_restore_ &&
            child_state_ == ChildStreamState::Ground && child_utf8_rem_ == 0) {
            if (pending_enable_bracketed_paste_ || pending_primary_below_clear_ ||
                pending_primary_cursor_clamp_ || pending_alt_clear_row_ > 0 ||
                pending_decstbm_reset_ || pending_decstbm_refresh_) {
                flush_pending_resize_sequences();
            }
            if (reserve_row && status_bar_dirty_) {
                render_status_bar_to_buf();
            }
        }
    }
}

void PtyShell::feed_ime_key(const KeyEvent& kev, std::string_view raw_fallback_bytes) {
    const ProcessResult res = session_.process_key(kev);
    if (!res.committed_text.empty()) {
        queue_to_child(res.committed_text);
    }
    if (!res.handled && !raw_fallback_bytes.empty()) {
        queue_to_child(raw_fallback_bytes);
    }
    status_bar_dirty_ = true;
}

void PtyShell::process_input_bytes(bool timeout_expired) {
    constexpr std::string_view kPasteStart = "\x1b[200~";
    constexpr std::string_view kPasteEnd = "\x1b[201~";

    while (!in_pending_.empty()) {
        // 0. Streaming OSC (`\x1b]...`) / DCS (`\x1bP...`) / APC (`\x1b_...`) / PM / SOS terminal reply passthrough:
        //    Forwards automated terminal query replies (e.g. fish 4.x XTVERSION, OSC 11 bg color, XTGETTCAP)
        //    100% intact to the child shell until BEL (0x07) or ST (`\x1b\`) without feeding bytes into ImeSession!
        if (in_ctrl_str_state_ != InputCtrlStringState::None) {
            std::size_t idx = 0;
            bool finished = false;
            while (idx < in_pending_.size()) {
                const auto uch = static_cast<std::uint8_t>(in_pending_[idx]);
                ++idx;
                if (in_ctrl_str_state_ == InputCtrlStringState::SawEsc) {
                    if (uch == '\\' || uch == 0x07u) {
                        in_ctrl_str_state_ = InputCtrlStringState::None;
                        in_ctrl_str_since_ms_ = 0;
                        finished = true;
                        break;
                    }
                    if (uch != 0x1Bu) {
                        in_ctrl_str_state_ = InputCtrlStringState::Body;
                    }
                } else {
                    if (uch == 0x07u) {
                        in_ctrl_str_state_ = InputCtrlStringState::None;
                        in_ctrl_str_since_ms_ = 0;
                        finished = true;
                        break;
                    }
                    if (uch == 0x1Bu) {
                        in_ctrl_str_state_ = InputCtrlStringState::SawEsc;
                    }
                }
            }
            queue_to_child(std::string_view(in_pending_).substr(0, idx));
            in_pending_.erase(0, idx);
            if (!finished && timeout_expired && in_ctrl_str_since_ms_ != 0 &&
                (monotonic_ms() - in_ctrl_str_since_ms_) >= 500) {
                in_ctrl_str_state_ = InputCtrlStringState::None;
                in_ctrl_str_since_ms_ = 0;
            }
            if (finished) continue;
            break;
        }

        // 1. Inside Bracketed Paste mode: forward raw bytes untouched until \x1b[201~
        if (in_bracketed_paste_) {
            const auto end_pos = in_pending_.find(kPasteEnd);
            if (end_pos != std::string::npos) {
                queue_to_child(std::string_view(in_pending_).substr(0, end_pos));
                if (child_wants_bracketed_paste_) {
                    queue_to_child(kPasteEnd);
                }
                in_pending_.erase(0, end_pos + kPasteEnd.size());
                in_bracketed_paste_ = false;
                continue;
            }
            // Keep up to 5 trailing bytes if they could be a split prefix of "\x1b[201~"
            std::size_t safe_len = in_pending_.size();
            const auto last_esc = in_pending_.rfind('\x1b');
            if (last_esc != std::string::npos && (in_pending_.size() - last_esc) < kPasteEnd.size()) {
                if (kPasteEnd.starts_with(std::string_view(in_pending_).substr(last_esc))) {
                    safe_len = last_esc;
                }
            }
            if (safe_len == 0) {
                break; // Wait for rest of \x1b[201~
            }
            queue_to_child(std::string_view(in_pending_).substr(0, safe_len));
            in_pending_.erase(0, safe_len);
            break;
        }

        const auto b0 = static_cast<std::uint8_t>(in_pending_[0]);

        // 2. Non-ASCII UTF-8 bytes (>= 0x80) pass straight through to child untouched
        if (b0 >= 0x80u) {
            if (session_.state() == SessionState::Composing || session_.state() == SessionState::TempEnglish) {
                session_.reset_composition();
                status_bar_dirty_ = true;
            }
            std::size_t ulen = 1;
            if ((b0 & 0xE0u) == 0xC0u && b0 >= 0xC2u) ulen = 2;
            else if ((b0 & 0xF0u) == 0xE0u) ulen = 3;
            else if ((b0 & 0xF8u) == 0xF0u && b0 <= 0xF4u) ulen = 4;

            std::size_t valid_avail = 1;
            const std::size_t check_lim = std::min(ulen, in_pending_.size());
            while (valid_avail < check_lim &&
                   (static_cast<std::uint8_t>(in_pending_[valid_avail]) & 0xC0u) == 0x80u) {
                ++valid_avail;
            }

            if (valid_avail < check_lim) {
                // Ill-formed / truncated high-byte sequence followed by non-continuation (e.g. ASCII keystroke):
                // flush only the stray high bytes so the subsequent ASCII keystroke is never swallowed!
                esc_pending_since_ms_ = 0;
                queue_to_child(std::string_view(in_pending_).substr(0, valid_avail));
                in_pending_.erase(0, valid_avail);
                continue;
            }
            if (in_pending_.size() < ulen && !timeout_expired) {
                if (esc_pending_since_ms_ == 0) esc_pending_since_ms_ = monotonic_ms();
                break; // Wait up to 25ms for split UTF-8 completion
            }
            esc_pending_since_ms_ = 0;
            const std::size_t take = std::min(ulen, in_pending_.size());
            queue_to_child(std::string_view(in_pending_).substr(0, take));
            in_pending_.erase(0, take);
            continue;
        }

        // 3. ESC / ANSI CSI & Bracketed Paste sequences
        if (b0 == 0x1Bu) {
            if (in_pending_.starts_with(kPasteStart)) {
                if (session_.state() == SessionState::Composing || session_.state() == SessionState::TempEnglish) {
                    session_.reset_composition();
                    status_bar_dirty_ = true;
                }
                if (child_wants_bracketed_paste_) {
                    queue_to_child(kPasteStart);
                }
                in_pending_.erase(0, kPasteStart.size());
                in_bracketed_paste_ = true;
                esc_pending_since_ms_ = 0;
                continue;
            }

            // Check if in_pending_ is a standalone Esc
            if (in_pending_.size() == 1) {
                if (!timeout_expired) {
                    if (esc_pending_since_ms_ == 0) esc_pending_since_ms_ = monotonic_ms();
                    break;
                }
                // Standalone Esc key confirmed after 25ms timeout!
                esc_pending_since_ms_ = 0;
                in_pending_.erase(0, 1);
                feed_ime_key(KeyEvent::special(KeyCode::Escape), "\x1b");
                continue;
            }

            const char b1 = in_pending_[1];

            // Handle OSC (`\x1b]`), DCS (`\x1bP`), APC (`\x1b_`), PM (`\x1b^`), SOS (`\x1bX`) terminal query responses
            // (such as fish 4.x `OSC 11` background color, `XTVERSION`, `XTGETTCAP`, and Kitty graphics replies)
            if (b1 == ']' || b1 == 'P' || b1 == '_' || b1 == '^' || b1 == 'X') {
                if (in_pending_.size() == 2) {
                    if (!timeout_expired) {
                        if (esc_pending_since_ms_ == 0) esc_pending_since_ms_ = monotonic_ms();
                        break;
                    }
                    // Lone 2-byte `\x1b]` / `\x1bP` after 25ms timeout -> human Alt+Key press!
                    esc_pending_since_ms_ = 0;
                    const std::string alt_seq = in_pending_.substr(0, 2);
                    in_pending_.erase(0, 2);
                    feed_ime_key(KeyEvent::ascii(b1, kModAlt), alt_seq);
                    continue;
                }
                // >= 3 bytes starting with `\x1b]` / `\x1bP` / `\x1b_`: automated terminal control string!
                esc_pending_since_ms_ = 0;
                queue_to_child(std::string_view(in_pending_).substr(0, 2));
                in_pending_.erase(0, 2);
                in_ctrl_str_state_ = InputCtrlStringState::Body;
                in_ctrl_str_since_ms_ = monotonic_ms();
                continue;
            }

            // Handle double-ESC + CSI/SS3 (rxvt / PuTTY Alt+Arrow `\x1b\x1b[D` or `\x1b\x1bOD`)
            if (b1 == '\x1b') {
                if (in_pending_.size() == 2 && !timeout_expired) {
                    if (esc_pending_since_ms_ == 0) esc_pending_since_ms_ = monotonic_ms();
                    break;
                }
                if (in_pending_.size() >= 3 && (in_pending_[2] == '[' || in_pending_[2] == 'O')) {
                    std::size_t end_idx = 3;
                    if (in_pending_[2] == '[') {
                        while (end_idx < in_pending_.size()) {
                            const auto c = static_cast<std::uint8_t>(in_pending_[end_idx]);
                            if (c >= 0x40u && c <= 0x7Eu) break;
                            ++end_idx;
                        }
                    } else {
                        end_idx = 3;
                    }
                    if (end_idx >= in_pending_.size()) {
                        if (!timeout_expired && in_pending_.size() < 16) {
                            if (esc_pending_since_ms_ == 0) esc_pending_since_ms_ = monotonic_ms();
                            break;
                        }
                        end_idx = in_pending_.size() - 1;
                    }
                    esc_pending_since_ms_ = 0;
                    const std::string seq = in_pending_.substr(0, end_idx + 1);
                    in_pending_.erase(0, end_idx + 1);
                    if (session_.state() == SessionState::Composing || session_.state() == SessionState::TempEnglish) {
                        session_.reset_composition();
                        status_bar_dirty_ = true;
                    }
                    queue_to_child(seq);
                    continue;
                }
                // Genuine double-Esc: process first Esc and loop for second Esc
                esc_pending_since_ms_ = 0;
                in_pending_.erase(0, 1);
                feed_ime_key(KeyEvent::special(KeyCode::Escape), "\x1b");
                continue;
            }

            if (b1 == '[') {
                // Parse CSI: \x1b [ <params> <final 0x40..0x7E>
                std::size_t end_idx = 2;
                while (end_idx < in_pending_.size()) {
                    const auto c = static_cast<std::uint8_t>(in_pending_[end_idx]);
                    if (c >= 0x40u && c <= 0x7Eu) break;
                    ++end_idx;
                }
                if (end_idx >= in_pending_.size()) {
                    if (!timeout_expired && in_pending_.size() < 256) {
                        if (esc_pending_since_ms_ == 0) esc_pending_since_ms_ = monotonic_ms();
                        break;
                    }
                    esc_pending_since_ms_ = 0;
                    if (in_pending_.size() == 2) {
                        // User pressed Alt+[ (`\x1b[`): dispatch as Alt+[ instead of leaking '[' as Chinese '【'!
                        in_pending_.erase(0, 2);
                        feed_ime_key(KeyEvent::ascii('[', kModAlt), "\x1b[");
                        continue;
                    }
                    // Overlong/incomplete CSI: forward raw bytes untouched
                    queue_to_child(in_pending_);
                    in_pending_.clear();
                    continue;
                }

                // Classic X10 / xterm2 mouse packet (`\x1b[M<cb><cx><cy>`, 6 bytes total — CentOS 7 Vim 7.4 default!)
                if (end_idx == 2 && in_pending_[2] == 'M') {
                    if (in_pending_.size() < 6) {
                        if (!timeout_expired) {
                            if (esc_pending_since_ms_ == 0) esc_pending_since_ms_ = monotonic_ms();
                            break;
                        }
                        esc_pending_since_ms_ = 0;
                        queue_to_child(in_pending_);
                        in_pending_.clear();
                        continue;
                    }
                    esc_pending_since_ms_ = 0;
                    if (session_.state() == SessionState::Composing || session_.state() == SessionState::TempEnglish) {
                        session_.reset_composition();
                        status_bar_dirty_ = true;
                    }
                    queue_to_child(std::string_view(in_pending_).substr(0, 6));
                    in_pending_.erase(0, 6);
                    continue;
                }

                esc_pending_since_ms_ = 0;
                const std::string seq = in_pending_.substr(0, end_idx + 1);
                in_pending_.erase(0, end_idx + 1);

                const char final_c = seq.back();
                const std::string_view params(seq.data() + 2, seq.size() - 3);
                const bool has_priv_prefix =
                    !params.empty() &&
                    (params.front() == '?' || params.front() == '>' || params.front() == '<' || params.front() == '=');
                const ParsedCsiModEvent csi_me = parse_csi_cursor_mod_event(params);

                if (!has_priv_prefix &&
                    (final_c == 'A' || final_c == 'B' || final_c == 'C' ||
                     final_c == 'D' || final_c == 'H' || final_c == 'F')) {
                    if (csi_me.event_type == 3) { // Kitty KeyRelease
                        if (session_.state() != SessionState::Composing && session_.state() != SessionState::TempEnglish) {
                            queue_to_child(seq);
                        }
                        continue;
                    }
                    if (csi_me.has_hyper_or_meta) {
                        if (session_.state() == SessionState::Composing || session_.state() == SessionState::TempEnglish) {
                            session_.reset_composition();
                            status_bar_dirty_ = true;
                        }
                        queue_to_child(seq);
                        continue;
                    }
                    KeyCode kc = KeyCode::Up;
                    if (final_c == 'B') kc = KeyCode::Down;
                    else if (final_c == 'C') kc = KeyCode::Right;
                    else if (final_c == 'D') kc = KeyCode::Left;
                    else if (final_c == 'H') kc = KeyCode::Home;
                    else if (final_c == 'F') kc = KeyCode::End;
                    feed_ime_key(KeyEvent::special(kc, csi_me.mods), seq);
                    continue;
                }

                // Full Kitty Keyboard Protocol (`CSI <cp>[:<shifted_cp>[:<base>]][;<mod>[:<ev>]]u`, e.g. fish 4.x `\x1b[=5u`)
                // Note: `!has_priv_prefix` ensures terminal query replies like `\x1b[?0u` pass straight through to fish!
                if (final_c == 'u' && !has_priv_prefix && !params.empty() &&
                    params.front() >= '0' && params.front() <= '9') {
                    const auto semi1 = params.find(';');
                    const std::string_view key_field = (semi1 == std::string_view::npos) ? params : params.substr(0, semi1);
                    std::string_view mod_field{};
                    if (semi1 != std::string_view::npos) {
                        const std::string_view after1 = params.substr(semi1 + 1);
                        const auto semi2 = after1.find(';');
                        mod_field = (semi2 == std::string_view::npos) ? after1 : after1.substr(0, semi2);
                    }

                    const auto c1 = key_field.find(':');
                    const std::string_view base_s = (c1 == std::string_view::npos) ? key_field : key_field.substr(0, c1);
                    std::string_view shifted_s{};
                    if (c1 != std::string_view::npos) {
                        const std::string_view after_c1 = key_field.substr(c1 + 1);
                        const auto c2 = after_c1.find(':');
                        shifted_s = (c2 == std::string_view::npos) ? after_c1 : after_c1.substr(0, c2);
                    }

                    const long base_cp = std::strtol(std::string(base_s).c_str(), nullptr, 10);
                    const long shifted_cp = shifted_s.empty() ? 0L : std::strtol(std::string(shifted_s).c_str(), nullptr, 10);
                    const ParsedCsiModEvent me = decode_csi_mod_field(mod_field);

                    if (me.event_type == 3) {
                        // Ignore Kitty KeyRelease events inside IME (forward to child only when not composing)
                        if (session_.state() != SessionState::Composing && session_.state() != SessionState::TempEnglish) {
                            queue_to_child(seq);
                        }
                        continue;
                    }
                    if (base_cp >= 57441 && base_cp <= 57454) {
                        // Standalone modifier key press (Shift/Ctrl/Alt/Super/CapsLock/NumLock): pass through without resetting preedit
                        queue_to_child(seq);
                        continue;
                    }
                    if (me.has_hyper_or_meta) {
                        if (session_.state() == SessionState::Composing || session_.state() == SessionState::TempEnglish) {
                            session_.reset_composition();
                            status_bar_dirty_ = true;
                        }
                        queue_to_child(seq);
                        continue;
                    }

                    if (base_cp == 27) { feed_ime_key(KeyEvent::special(KeyCode::Escape, me.mods), seq); continue; }
                    if (base_cp == 13 || base_cp == 57414) { feed_ime_key(KeyEvent::special(KeyCode::Enter, me.mods), seq); continue; }
                    if (base_cp == 9) { feed_ime_key(KeyEvent::special(KeyCode::Tab, me.mods), seq); continue; }
                    if (base_cp == 127 || base_cp == 8) { feed_ime_key(KeyEvent::special(KeyCode::Backspace, me.mods), seq); continue; }

                    long mapped_ascii = 0;
                    if (base_cp >= 0x20 && base_cp <= 0x7E) mapped_ascii = base_cp;
                    else if (base_cp >= 57399 && base_cp <= 57408) mapped_ascii = '0' + (base_cp - 57399);
                    else if (base_cp == 57409) mapped_ascii = '.';
                    else if (base_cp == 57410) mapped_ascii = '/';
                    else if (base_cp == 57411) mapped_ascii = '*';
                    else if (base_cp == 57412) mapped_ascii = '-';
                    else if (base_cp == 57413) mapped_ascii = '+';
                    else if (base_cp == 57415) mapped_ascii = '=';

                    if (mapped_ascii >= 0x20 && mapped_ascii <= 0x7E) {
                        const bool has_non_shift_mod = ((me.mods & (kModCtrl | kModAlt | kModSuper)) != 0);
                        if (!has_non_shift_mod) {
                            const bool shift_held = ((me.mods & kModShift) != 0);
                            char eff = static_cast<char>(mapped_ascii);
                            if (shift_held && shifted_cp >= 0x20 && shifted_cp <= 0x7E) {
                                eff = static_cast<char>(shifted_cp);
                            } else if (eff >= 'a' && eff <= 'z' && (shift_held != me.caps_lock)) {
                                eff = static_cast<char>(eff - 'a' + 'A');
                            }
                            feed_ime_key(KeyEvent::ascii(eff, kModNone), seq);
                        } else {
                            feed_ime_key(KeyEvent::ascii(static_cast<char>(mapped_ascii), me.mods), seq);
                        }
                        continue;
                    }
                }

                if (final_c == '~' && !has_priv_prefix) {
                    if (csi_me.event_type == 3) {
                        if (session_.state() != SessionState::Composing && session_.state() != SessionState::TempEnglish) {
                            queue_to_child(seq);
                        }
                        continue;
                    }
                    if (csi_me.has_hyper_or_meta) {
                        if (session_.state() == SessionState::Composing || session_.state() == SessionState::TempEnglish) {
                            session_.reset_composition();
                            status_bar_dirty_ = true;
                        }
                        queue_to_child(seq);
                        continue;
                    }
                    const auto semi = params.find(';');
                    const std::string_view first_p = (semi == std::string_view::npos) ? params : params.substr(0, semi);
                    // Xterm modifyOtherKeys (`\x1b[27;<mod>;<cp>~`)
                    if (first_p == "27" && semi != std::string_view::npos) {
                        const std::string_view rest = params.substr(semi + 1);
                        const auto semi2 = rest.find(';');
                        if (semi2 != std::string_view::npos) {
                            const ParsedCsiModEvent mke = decode_csi_mod_field(rest.substr(0, semi2));
                            const long cp = std::strtol(std::string(rest.substr(semi2 + 1)).c_str(), nullptr, 10);
                            if (mke.event_type == 3) { continue; }
                            if (cp == 27) { feed_ime_key(KeyEvent::special(KeyCode::Escape, mke.mods), seq); continue; }
                            if (cp == 13) { feed_ime_key(KeyEvent::special(KeyCode::Enter, mke.mods), seq); continue; }
                            if (cp == 9) { feed_ime_key(KeyEvent::special(KeyCode::Tab, mke.mods), seq); continue; }
                            if (cp == 127 || cp == 8) { feed_ime_key(KeyEvent::special(KeyCode::Backspace, mke.mods), seq); continue; }
                            if (cp >= 0x20 && cp <= 0x7E && !mke.has_hyper_or_meta) {
                                const bool has_non_shift = ((mke.mods & (kModCtrl | kModAlt | kModSuper)) != 0);
                                const std::uint8_t eff_mods = has_non_shift ? mke.mods : static_cast<std::uint8_t>(kModNone);
                                feed_ime_key(KeyEvent::ascii(static_cast<char>(cp), eff_mods), seq);
                                continue;
                            }
                        }
                    }
                    if (first_p == "5") { feed_ime_key(KeyEvent::special(KeyCode::PageUp, csi_me.mods), seq); continue; }
                    if (first_p == "6") { feed_ime_key(KeyEvent::special(KeyCode::PageDown, csi_me.mods), seq); continue; }
                    if (first_p == "3") { feed_ime_key(KeyEvent::special(KeyCode::Delete, csi_me.mods), seq); continue; }
                    if (first_p == "1" || first_p == "7") { feed_ime_key(KeyEvent::special(KeyCode::Home, csi_me.mods), seq); continue; }
                    if (first_p == "4" || first_p == "8") { feed_ime_key(KeyEvent::special(KeyCode::End, csi_me.mods), seq); continue; }
                }
                // Unrecognized CSI sequence — forward untouched
                queue_to_child(seq);
                continue;
            }

            if (b1 == 'O') {
                if (in_pending_.size() < 3 && !timeout_expired) {
                    if (esc_pending_since_ms_ == 0) esc_pending_since_ms_ = monotonic_ms();
                    break;
                }
                if (in_pending_.size() >= 3) {
                    esc_pending_since_ms_ = 0;
                    const std::string seq = in_pending_.substr(0, 3);
                    in_pending_.erase(0, 3);
                    switch (seq[2]) {
                        case 'A': feed_ime_key(KeyEvent::special(KeyCode::Up), seq); break;
                        case 'B': feed_ime_key(KeyEvent::special(KeyCode::Down), seq); break;
                        case 'C': feed_ime_key(KeyEvent::special(KeyCode::Right), seq); break;
                        case 'D': feed_ime_key(KeyEvent::special(KeyCode::Left), seq); break;
                        case 'H': feed_ime_key(KeyEvent::special(KeyCode::Home), seq); break;
                        case 'F': feed_ime_key(KeyEvent::special(KeyCode::End), seq); break;
                        default: queue_to_child(seq); break;
                    }
                    continue;
                }
            }

            // Alt+Key (\x1b + char)
            esc_pending_since_ms_ = 0;
            const std::string alt_seq = in_pending_.substr(0, 2);
            in_pending_.erase(0, 2);
            feed_ime_key(KeyEvent::ascii(alt_seq[1], kModAlt), alt_seq);
            continue;
        }

        // 4. Control characters & printable ASCII
        in_pending_.erase(0, 1);
        const char ch = static_cast<char>(b0);

        // Ctrl+Space (0x00) or Ctrl+\ (0x1C): toggle Chinese / English mode!
        if (b0 == 0x00u || b0 == 0x1Cu) {
            feed_ime_key(KeyEvent::special(KeyCode::ToggleMode), {});
            continue;
        }
        if (b0 == 0x7Fu || b0 == 0x08u) {
            feed_ime_key(KeyEvent::special(KeyCode::Backspace), std::string_view(&ch, 1));
            continue;
        }
        if (b0 == '\r' || b0 == '\n') {
            feed_ime_key(KeyEvent::special(KeyCode::Enter), std::string_view(&ch, 1));
            continue;
        }
        if (b0 == '\t') {
            feed_ime_key(KeyEvent::special(KeyCode::Tab), std::string_view(&ch, 1));
            continue;
        }
        if (b0 < 0x20u) {
            // Ctrl+A..Ctrl+Z (0x01..0x1A) or Ctrl+] / Ctrl+^ / Ctrl+_ (0x1D..0x1F)
            char base = '?';
            if (b0 >= 0x01u && b0 <= 0x1Au) {
                base = static_cast<char>('a' + (b0 - 1));
            } else if (b0 == 0x1Du) {
                base = ']';
            } else if (b0 == 0x1Eu) {
                base = '^';
            } else if (b0 == 0x1Fu) {
                base = '_';
            }
            feed_ime_key(KeyEvent::ascii(base, kModCtrl), std::string_view(&ch, 1));
            continue;
        }

        feed_ime_key(KeyEvent::ascii(ch), std::string_view(&ch, 1));
    }

    if (reserve_row_ && status_bar_dirty_ && !pending_post_alt_restore_ &&
        child_state_ == ChildStreamState::Ground && child_utf8_rem_ == 0) {
        render_status_bar_to_buf();
    }
}

int PtyShell::run(const PtyShellOptions& opts) {
    const int in_fd = opts.outer_in_fd;
    const int out_fd = opts.outer_out_fd;

    const auto pty_res = allocate_pty_nosudo();
    if (!pty_res) {
        return 1;
    }
    const int master_fd = pty_res->master_fd;
    const std::string slave_path = pty_res->slave_path;

    update_window_size(master_fd, in_fd, out_fd, opts.reserve_status_row);

    // Self-pipe for zero-TOCTOU async-signal-safe poll() wakeup (Linux 1.0 pipe + fcntl, nr < 314)
    int sig_pipe[2]{-1, -1};
    if (::pipe(sig_pipe) == 0) {
        for (int pfd : sig_pipe) {
            const int fd_fl = ::fcntl(pfd, F_GETFD, 0);
            if (fd_fl >= 0) (void)::fcntl(pfd, F_SETFD, fd_fl | FD_CLOEXEC);
            const int st_fl = ::fcntl(pfd, F_GETFL, 0);
            if (st_fl >= 0) (void)::fcntl(pfd, F_SETFL, st_fl | O_NONBLOCK);
        }
    }
    g_pty_sigwinch = 0;
    g_pty_term_sig = 0;
    g_pty_sig_write_fd = sig_pipe[1];

    // Put outer terminal into raw mode if `in_fd` is a TTY (without touching O_NONBLOCK!)
    struct termios orig_termios{};
    const bool outer_is_tty = (::isatty(in_fd) == 1 && ::tcgetattr(in_fd, &orig_termios) == 0);
    if (outer_is_tty) {
        struct termios raw = orig_termios;
        ::cfmakeraw(&raw);
        raw.c_cc[VMIN] = 1;
        raw.c_cc[VTIME] = 0;
        (void)::tcsetattr(in_fd, TCSANOW, &raw);
    }

    struct sigaction sa_ign{}, old_pipe{};
    sa_ign.sa_handler = SIG_IGN;
    sigemptyset(&sa_ign.sa_mask);
    (void)::sigaction(SIGPIPE, &sa_ign, &old_pipe);

    struct sigaction sa_pty{}, old_winch{}, old_term{}, old_hup{}, old_int{}, old_quit{};
    sa_pty.sa_handler = handle_pty_signal;
    sigemptyset(&sa_pty.sa_mask);
    sa_pty.sa_flags = 0;
    (void)::sigaction(SIGWINCH, &sa_pty, &old_winch);
    (void)::sigaction(SIGTERM, &sa_pty, &old_term);
    (void)::sigaction(SIGHUP, &sa_pty, &old_hup);
    (void)::sigaction(SIGINT, &sa_pty, &old_int);
    (void)::sigaction(SIGQUIT, &sa_pty, &old_quit);

    auto restore_signals_and_pipe = [&]() noexcept {
        g_pty_sig_write_fd = -1;
        (void)::sigaction(SIGWINCH, &old_winch, nullptr);
        (void)::sigaction(SIGTERM, &old_term, nullptr);
        (void)::sigaction(SIGHUP, &old_hup, nullptr);
        (void)::sigaction(SIGINT, &old_int, nullptr);
        (void)::sigaction(SIGQUIT, &old_quit, nullptr);
        (void)::sigaction(SIGPIPE, &old_pipe, nullptr);
        if (sig_pipe[0] >= 0) { ::close(sig_pipe[0]); sig_pipe[0] = -1; }
        if (sig_pipe[1] >= 0) { ::close(sig_pipe[1]); sig_pipe[1] = -1; }
    };

    const pid_t child_pid = ::fork();
    if (child_pid < 0) {
        if (outer_is_tty) (void)::tcsetattr(in_fd, TCSANOW, &orig_termios);
        restore_signals_and_pipe();
        ::close(master_fd);
        return 1;
    }

    if (child_pid == 0) {
        // Child process: reset signal handlers & mask, acquire controlling TTY, and exec
        ::close(master_fd);
        if (sig_pipe[0] >= 0) ::close(sig_pipe[0]);
        if (sig_pipe[1] >= 0) ::close(sig_pipe[1]);

        const int sigs[] = {SIGINT, SIGQUIT, SIGTERM, SIGHUP, SIGPIPE, SIGCHLD, SIGWINCH, SIGTSTP, SIGTTIN, SIGTTOU};
        for (int s : sigs) {
            std::signal(s, SIG_DFL);
        }
        sigset_t empty_mask;
        sigemptyset(&empty_mask);
        (void)::sigprocmask(SIG_SETMASK, &empty_mask, nullptr);

        (void)::setsid();
        const int slave_fd = ::open(slave_path.c_str(), O_RDWR);
        if (slave_fd < 0) {
            _exit(127);
        }
        (void)::ioctl(slave_fd, TIOCSCTTY, 0);
        if (outer_is_tty) {
            (void)::tcsetattr(slave_fd, TCSANOW, &orig_termios);
        }

        (void)::dup2(slave_fd, STDIN_FILENO);
        (void)::dup2(slave_fd, STDOUT_FILENO);
        (void)::dup2(slave_fd, STDERR_FILENO);
        if (slave_fd > 2) ::close(slave_fd);

        std::vector<std::string> argv_store = opts.command_argv;
        if (argv_store.empty()) {
            const char* sh = std::getenv("SHELL");
            if (sh == nullptr || sh[0] == '\0') sh = "/bin/bash";
            argv_store.emplace_back(sh);
        }
        std::vector<char*> c_argv;
        c_argv.reserve(argv_store.size() + 1);
        for (auto& s : argv_store) c_argv.push_back(s.data());
        c_argv.push_back(nullptr);

        ::execvp(c_argv[0], c_argv.data());
        if (opts.command_argv.empty()) {
            char sh_fallback[] = "/bin/sh";
            char* fb_argv[] = {sh_fallback, nullptr};
            ::execvp(fb_argv[0], fb_argv);
        }
        _exit(127);
    }

    // Parent loop: initialize outer scroll region & bracketed paste mode
    maintain_outer_bracketed_paste_ = (reserve_row_ || outer_is_tty);
    min_cols_since_paint_ = real_cols_;
    if (reserve_row_) {
        queue_to_stdout("\x1b[?2004h\x1b[1;" + std::to_string(child_rows_) + "r");
        render_status_bar_to_buf();
    } else if (outer_is_tty) {
        queue_to_stdout("\x1b[?2004h");
    }

    bool outer_in_open = (in_fd >= 0);
    bool child_pty_open = true;
    constexpr std::size_t kBackpressureLimit = 65536;

    int caught_term_sig = 0;

    while (child_pty_open || (to_stdout_off_ < to_stdout_buf_.size())) {
        if (g_pty_term_sig != 0) {
            caught_term_sig = static_cast<int>(g_pty_term_sig);
            g_pty_term_sig = 0;
            if (::kill(-child_pid, caught_term_sig) != 0) {
                (void)::kill(child_pid, caught_term_sig);
            }
            break;
        }

        if (g_pty_sigwinch != 0) {
            g_pty_sigwinch = 0;
            const int prev_real_rows = real_rows_;
            const int prev_real_cols = real_cols_;
            const bool was_reserved = reserve_row_;
            update_window_size(master_fd, in_fd, out_fd, opts.reserve_status_row);
            if (reserve_row_ && !maintain_outer_bracketed_paste_) {
                maintain_outer_bracketed_paste_ = true;
                pending_enable_bracketed_paste_ = true;
            }
            if (min_cols_since_paint_ > 0) {
                min_cols_since_paint_ = std::min(min_cols_since_paint_, real_cols_);
            } else {
                min_cols_since_paint_ = real_cols_;
            }

            if (child_in_alt_screen_) {
                if (prev_real_rows != real_rows_ || prev_real_cols != real_cols_) {
                    alt_screen_resized_ = true;
                }
                if (was_reserved && (prev_real_rows != real_rows_ || !reserve_row_)) {
                    if (pending_alt_clear_row_ == 0) {
                        pending_alt_clear_row_ =
                            (last_painted_status_row_ > 0) ? last_painted_status_row_ : prev_real_rows;
                    }
                }
            } else {
                if ((was_reserved &&
                     (prev_real_rows != real_rows_ || prev_real_cols != real_cols_ || !reserve_row_)) ||
                    (!was_reserved && reserve_row_)) {
                    pending_primary_below_clear_ = true;
                    if (was_reserved && !reserve_row_) {
                        pending_primary_shrink_to_unreserved_ = true;
                    } else if (reserve_row_) {
                        pending_primary_shrink_to_unreserved_ = false;
                    }
                }
            }
            if (was_reserved && !reserve_row_) {
                pending_decstbm_reset_ = true;
                pending_decstbm_refresh_ = false;
            } else if (reserve_row_) {
                pending_decstbm_refresh_ = true;
                pending_decstbm_reset_ = false;
                status_bar_dirty_ = true;
            }

            if (!pending_post_alt_restore_ &&
                child_state_ == ChildStreamState::Ground && child_utf8_rem_ == 0) {
                flush_pending_resize_sequences();
                if (reserve_row_ && status_bar_dirty_) {
                    render_status_bar_to_buf();
                }
            }
        }

        const std::size_t pending_to_child = to_child_buf_.size() - to_child_off_;
        const std::size_t pending_to_stdout = to_stdout_buf_.size() - to_stdout_off_;

        struct pollfd pfds[4]{};
        // Slot 0: outer_in_fd (read user keystrokes when to_child_buf < 64KB backpressure cap)
        pfds[0].fd = (outer_in_open && child_pty_open && pending_to_child < kBackpressureLimit) ? in_fd : -1;
        pfds[0].events = POLLIN;

        // Slot 1: master_fd (disable fd when events == 0 so unmasked POLLHUP never causes 100% CPU spin under backpressure!)
        const short master_events = static_cast<short>(
            ((pending_to_stdout < kBackpressureLimit) ? POLLIN : 0) |
            ((pending_to_child > 0) ? POLLOUT : 0));
        pfds[1].fd = (child_pty_open && master_events != 0) ? master_fd : -1;
        pfds[1].events = master_events;

        // Slot 2: outer_out_fd (flush pending to_stdout_buf in <= 4096B non-blocking chunks)
        pfds[2].fd = (pending_to_stdout > 0) ? out_fd : -1;
        pfds[2].events = POLLOUT;

        // Slot 3: signal self-pipe (zero-latency SIGWINCH / termination wakeup)
        pfds[3].fd = sig_pipe[0];
        pfds[3].events = POLLIN;

        int timeout_ms = 2000;
        if (esc_pending_since_ms_ != 0) {
            const std::int64_t elapsed = monotonic_ms() - esc_pending_since_ms_;
            timeout_ms = static_cast<int>(std::max<std::int64_t>(0, 25 - elapsed));
        }
        if (pending_post_alt_restore_ && post_alt_restore_since_ms_ != 0) {
            const std::int64_t elapsed = monotonic_ms() - post_alt_restore_since_ms_;
            const int alt_rem = static_cast<int>(std::max<std::int64_t>(0, 25 - elapsed));
            timeout_ms = std::min(timeout_ms, alt_rem);
        }
        if (timeout_ms == 2000) {
            if (in_ctrl_str_state_ != InputCtrlStringState::None && in_ctrl_str_since_ms_ != 0) {
                const std::int64_t elapsed = monotonic_ms() - in_ctrl_str_since_ms_;
                timeout_ms = static_cast<int>(std::max<std::int64_t>(0, 500 - elapsed));
            } else if (user_dict_.is_dirty()) {
                timeout_ms = 500;
            }
        }

        const int prc = ::poll(pfds, 4, timeout_ms);
        if (prc < 0) {
            if (errno == EINTR) continue;
            break;
        }

        if (pfds[3].fd >= 0 && (pfds[3].revents & POLLIN) != 0) {
            char drain[64];
            while (::read(sig_pipe[0], drain, sizeof(drain)) > 0) {}
        }

        // 1. Flush pending bytes to outer_out_fd (max 4096B per POLLOUT ready wakeup so non-O_NONBLOCK fd never blocks!)
        if (pfds[2].fd >= 0 && (pfds[2].revents & (POLLOUT | POLLERR | POLLHUP)) != 0) {
            const std::size_t chunk = std::min<std::size_t>(4096, to_stdout_buf_.size() - to_stdout_off_);
            const ssize_t nw = ::write(out_fd, to_stdout_buf_.data() + to_stdout_off_, chunk);
            if (nw > 0) {
                to_stdout_off_ += static_cast<std::size_t>(nw);
                compact_out_buffer(to_stdout_buf_, to_stdout_off_);
            } else if (nw < 0 && errno != EINTR && errno != EAGAIN) {
                to_stdout_buf_.clear();
                to_stdout_off_ = 0;
                break;
            }
        }

        // 2. Flush pending bytes to non-blocking PTY master_fd
        if (pfds[1].fd >= 0 && (pfds[1].revents & POLLOUT) != 0) {
            while (to_child_off_ < to_child_buf_.size()) {
                const ssize_t nw = ::write(master_fd,
                                           to_child_buf_.data() + to_child_off_,
                                           to_child_buf_.size() - to_child_off_);
                if (nw > 0) {
                    to_child_off_ += static_cast<std::size_t>(nw);
                } else {
                    if (nw < 0 && errno == EINTR) continue;
                    break;
                }
            }
            compact_out_buffer(to_child_buf_, to_child_off_);
        }

        // 3. Drain child output from master_fd (CRITICAL: drain POLLIN even when POLLHUP is set!)
        if (pfds[1].fd >= 0 && (pfds[1].revents & (POLLIN | POLLHUP | POLLERR)) != 0) {
            char rbuf[8192];
            while ((to_stdout_buf_.size() - to_stdout_off_) < kBackpressureLimit * 2) {
                const ssize_t nr = ::read(master_fd, rbuf, sizeof(rbuf));
                if (nr > 0) {
                    filter_child_output(std::string_view(rbuf, static_cast<std::size_t>(nr)), reserve_row_);
                } else if (nr == 0) {
                    child_pty_open = false;
                    break;
                } else {
                    if (errno == EINTR) continue;
                    if (errno == EAGAIN || errno == EWOULDBLOCK) {
                        // If POLLHUP was set and read returned EAGAIN, nothing left to drain
                        if ((pfds[1].revents & POLLHUP) != 0) {
                            child_pty_open = false;
                        }
                    } else {
                        // EIO on Linux PTY master when slave closes
                        child_pty_open = false;
                    }
                    break;
                }
            }
        }

        // 4. Read user input from outer_in_fd
        if (pfds[0].fd >= 0 && (pfds[0].revents & (POLLIN | POLLHUP | POLLERR)) != 0) {
            char ibuf[4096];
            const ssize_t nr = ::read(in_fd, ibuf, sizeof(ibuf));
            if (nr > 0) {
                const std::string_view chunk(ibuf, static_cast<std::size_t>(nr));
                // Raw ASCII burst paste detector: if IdleChinese, no pending ESC, and all bytes are safe printable/newline burst bytes,
                // pass burst straight through untouched so pasting URLs/code over SSH never triggers Chinese conversion!
                if (in_pending_.empty() && !in_bracketed_paste_ &&
                    in_ctrl_str_state_ == InputCtrlStringState::None &&
                    session_.state() == SessionState::IdleChinese &&
                    is_safe_burst_paste_chunk(chunk)) {
                    if (chunk.back() >= '0' && chunk.back() <= '9') {
                        (void)session_.process_key(KeyEvent::ascii(chunk.back()));
                    } else {
                        session_.reset_composition();
                    }
                    queue_to_child(chunk);
                } else {
                    in_pending_.append(chunk);
                    esc_pending_since_ms_ = 0;
                    process_input_bytes(/*timeout_expired=*/false);
                }
            } else if (nr == 0 || (nr < 0 && errno != EINTR && errno != EAGAIN)) {
                outer_in_open = false;
                if (!in_pending_.empty()) {
                    process_input_bytes(/*timeout_expired=*/true);
                }
            }
        } else {
            if (esc_pending_since_ms_ != 0 && (monotonic_ms() - esc_pending_since_ms_) >= 25) {
                process_input_bytes(/*timeout_expired=*/true);
            }
            if (in_ctrl_str_state_ != InputCtrlStringState::None &&
                in_ctrl_str_since_ms_ != 0 &&
                (monotonic_ms() - in_ctrl_str_since_ms_) >= 500) {
                in_ctrl_str_state_ = InputCtrlStringState::None;
                in_ctrl_str_since_ms_ = 0;
            }
        }

        if (pending_post_alt_restore_ &&
            (!child_pty_open ||
             (post_alt_restore_since_ms_ != 0 && (monotonic_ms() - post_alt_restore_since_ms_) >= 25))) {
            if (child_state_ == ChildStreamState::Ground && child_utf8_rem_ == 0) {
                complete_post_alt_restore();
                flush_pending_resize_sequences();
                if (reserve_row_ && status_bar_dirty_) {
                    render_status_bar_to_buf();
                }
            }
        }

        (void)user_dict_.flush_if_due(monotonic_ms(), 3000);
    }

    // Restore outer terminal state cleanly (SIGPIPE is ignored so broken pipe never aborts cleanup!)
    std::string kitty_kbd_reset;
    if (child_pushed_kitty_kbd_) kitty_kbd_reset.append("\x1b[<u");
    if (child_set_kitty_kbd_) kitty_kbd_reset.append("\x1b[=0u");

    if (reserve_row_) {
        const std::string cleanup =
            kitty_kbd_reset +
            "\x1b" "7\x1b[?6l\x1b[9999;1H\x1b[0m\x1b[2K\x1b" "8"
            "\x1b" "7\x1b[r\x1b" "8\x1b[?7h\x1b[?25h\x1b[?2004l";
        (void)::write(out_fd, cleanup.data(), cleanup.size());
    } else if (maintain_outer_bracketed_paste_ || !kitty_kbd_reset.empty()) {
        std::string cleanup = kitty_kbd_reset;
        if (maintain_outer_bracketed_paste_) cleanup.append("\x1b[?2004l");
        if (!cleanup.empty()) {
            (void)::write(out_fd, cleanup.data(), cleanup.size());
        }
    }

    if (outer_is_tty) {
        (void)::tcsetattr(in_fd, TCSANOW, &orig_termios);
    }
    // Closing master_fd automatically delivers kernel SIGHUP to child's controlling TTY foreground group
    ::close(master_fd);
    (void)user_dict_.flush();
    restore_signals_and_pipe();

    int wstatus = 0;
    while (::waitpid(child_pid, &wstatus, 0) < 0) {
        if (errno != EINTR) break;
    }
    if (caught_term_sig != 0) {
        return 128 + caught_term_sig;
    }
    if (WIFEXITED(wstatus)) {
        return WEXITSTATUS(wstatus);
    }
    if (WIFSIGNALED(wstatus)) {
        return 128 + WTERMSIG(wstatus);
    }
    return 0;
}

} // namespace flypy
