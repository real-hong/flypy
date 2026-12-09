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

void handle_sigwinch(int) noexcept {
    g_pty_sigwinch = 1;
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
    real_cols_ = std::max<int>(20, ws.ws_col);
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

    int top = 1;
    int bot = child_rows_;
    if (!csi_params.empty()) {
        const auto semi = csi_params.find(';');
        const std::string_view p1 = (semi == std::string_view::npos) ? csi_params : csi_params.substr(0, semi);
        const std::string_view p2 = (semi == std::string_view::npos) ? std::string_view{} : csi_params.substr(semi + 1);
        if (!p1.empty()) {
            const long v1 = std::strtol(std::string(p1).c_str(), nullptr, 10);
            if (v1 > 0) top = static_cast<int>(v1);
        }
        if (semi != std::string_view::npos && !p2.empty()) {
            const long v2 = std::strtol(std::string(p2).c_str(), nullptr, 10);
            if (v2 > 0) bot = static_cast<int>(v2);
        }
    }
    top = std::clamp(top, 1, child_rows_);
    bot = std::clamp(bot, top, child_rows_);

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
    const int max_w = std::max(4, real_cols_ - 1);
    const std::string_view clipped = utf8::truncate_to_cols(plain, max_w);
    const int used_w = utf8::display_width(clipped);
    const int pad_spaces = std::max(0, max_w - used_w);

    // Use DEC DECSC (\x1b7) + disable autowrap (\x1b[?7l) + paint row + DECRC (\x1b8 restores autowrap & cursor!)
    std::string seq;
    seq.reserve(clipped.size() + static_cast<std::size_t>(pad_spaces) + 64);
    seq.append("\x1b" "7\x1b[?7l\x1b[");
    seq.append(std::to_string(real_rows_));
    seq.append(";1H\x1b[0m\x1b[48;5;236;38;5;254m");
    seq.append(clipped);
    seq.append(static_cast<std::size_t>(pad_spaces), ' ');
    seq.append("\x1b[0m\x1b" "8");

    queue_to_stdout(seq);
    status_bar_dirty_ = false;
}

void PtyShell::filter_child_output(std::string_view chunk, bool reserve_row) {
    for (std::size_t i = 0; i < chunk.size(); ++i) {
        const char ch = chunk[i];
        const auto uch = static_cast<std::uint8_t>(ch);

        if (child_state_ == ChildStreamState::Ground) {
            if (child_utf8_rem_ > 0) {
                queue_to_stdout(std::string_view(&ch, 1));
                if ((uch & 0xC0u) == 0x80u) {
                    --child_utf8_rem_;
                } else {
                    child_utf8_rem_ = 0;
                }
            } else if (uch == 0x1Bu) {
                child_state_ = ChildStreamState::Esc;
            } else {
                queue_to_stdout(std::string_view(&ch, 1));
                if ((uch & 0xE0u) == 0xC0u) child_utf8_rem_ = 1;
                else if ((uch & 0xF0u) == 0xE0u) child_utf8_rem_ = 2;
                else if ((uch & 0xF8u) == 0xF0u) child_utf8_rem_ = 3;
            }
        } else if (child_state_ == ChildStreamState::Esc) {
            if (ch == '[') {
                child_state_ = ChildStreamState::Csi;
                child_csi_buf_.clear();
            } else if (ch == ']') {
                queue_to_stdout("\x1b]");
                child_state_ = ChildStreamState::Osc;
            } else {
                queue_to_stdout("\x1b");
                queue_to_stdout(std::string_view(&ch, 1));
                if (ch == 'c' && reserve_row) { // RIS full terminal reset
                    queue_to_stdout("\x1b[1;" + std::to_string(child_rows_) + "r");
                    status_bar_dirty_ = true;
                }
                child_state_ = ChildStreamState::Ground;
            }
        } else if (child_state_ == ChildStreamState::Csi) {
            if (uch >= 0x40u && uch <= 0x7Eu) {
                // Final CSI byte reached!
                if (ch == 'r') {
                    // Inline rewrite DECSTBM (\x1b[...r) without extra cursor-home side effects!
                    append_clamped_decstbm(child_csi_buf_);
                } else {
                    queue_to_stdout("\x1b[");
                    queue_to_stdout(child_csi_buf_);
                    queue_to_stdout(std::string_view(&ch, 1));

                    if (ch == 'J') {
                        // \x1b[J, \x1b[0J, \x1b[2J, \x1b[3J erase display (including bottom row!)
                        if (child_csi_buf_.empty() || child_csi_buf_ == "0" ||
                            child_csi_buf_ == "2" || child_csi_buf_ == "3") {
                            status_bar_dirty_ = true;
                        }
                    } else if ((ch == 'h' || ch == 'l') && child_csi_buf_.starts_with("?")) {
                        if (child_csi_buf_ == "?2004") {
                            child_wants_bracketed_paste_ = (ch == 'h');
                        } else if (child_csi_buf_ == "?1049" || child_csi_buf_ == "?47" ||
                                   child_csi_buf_ == "?1047") {
                            if (reserve_row) {
                                queue_to_stdout("\x1b[1;" + std::to_string(child_rows_) + "r");
                                status_bar_dirty_ = true;
                            }
                        }
                    }
                }
                child_csi_buf_.clear();
                child_state_ = ChildStreamState::Ground;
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
            if (uch == 0x07u) { // BEL terminates OSC
                child_state_ = ChildStreamState::Ground;
            } else if (uch == 0x1Bu) {
                child_state_ = ChildStreamState::OscEsc;
            }
        } else if (child_state_ == ChildStreamState::OscEsc) {
            queue_to_stdout(std::string_view(&ch, 1));
            child_state_ = ChildStreamState::Ground;
        }

        if (reserve_row && status_bar_dirty_ &&
            child_state_ == ChildStreamState::Ground && child_utf8_rem_ == 0) {
            render_status_bar_to_buf();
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
            if ((b0 & 0xE0u) == 0xC0u) ulen = 2;
            else if ((b0 & 0xF0u) == 0xE0u) ulen = 3;
            else if ((b0 & 0xF8u) == 0xF0u) ulen = 4;
            if (in_pending_.size() < ulen && !timeout_expired) {
                break; // Wait for split UTF-8 completion
            }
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

            // Check if in_pending_ is a prefix of \x1b[200~ or an incomplete CSI / SS3 sequence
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
            if (b1 == '[') {
                // Parse CSI: \x1b [ <params> <final 0x40..0x7E>
                std::size_t end_idx = 2;
                while (end_idx < in_pending_.size()) {
                    const auto c = static_cast<std::uint8_t>(in_pending_[end_idx]);
                    if (c >= 0x40u && c <= 0x7Eu) break;
                    ++end_idx;
                }
                if (end_idx >= in_pending_.size()) {
                    if (!timeout_expired && in_pending_.size() < 16) {
                        if (esc_pending_since_ms_ == 0) esc_pending_since_ms_ = monotonic_ms();
                        break;
                    }
                    // Timed out incomplete CSI — flush raw Esc
                    esc_pending_since_ms_ = 0;
                    in_pending_.erase(0, 1);
                    feed_ime_key(KeyEvent::special(KeyCode::Escape), "\x1b");
                    continue;
                }

                esc_pending_since_ms_ = 0;
                const std::string seq = in_pending_.substr(0, end_idx + 1);
                in_pending_.erase(0, end_idx + 1);

                const char final_c = seq.back();
                const std::string_view params(seq.data() + 2, seq.size() - 3);

                if (final_c == 'A') { feed_ime_key(KeyEvent::special(KeyCode::Up), seq); continue; }
                if (final_c == 'B') { feed_ime_key(KeyEvent::special(KeyCode::Down), seq); continue; }
                if (final_c == 'C') { feed_ime_key(KeyEvent::special(KeyCode::Right), seq); continue; }
                if (final_c == 'D') { feed_ime_key(KeyEvent::special(KeyCode::Left), seq); continue; }
                if (final_c == 'H') { feed_ime_key(KeyEvent::special(KeyCode::Home), seq); continue; }
                if (final_c == 'F') { feed_ime_key(KeyEvent::special(KeyCode::End), seq); continue; }
                if (final_c == '~') {
                    if (params == "5") { feed_ime_key(KeyEvent::special(KeyCode::PageUp), seq); continue; }
                    if (params == "6") { feed_ime_key(KeyEvent::special(KeyCode::PageDown), seq); continue; }
                    if (params == "3") { feed_ime_key(KeyEvent::special(KeyCode::Delete), seq); continue; }
                    if (params == "3;5") { feed_ime_key(KeyEvent::special(KeyCode::Delete, kModCtrl), seq); continue; }
                    if (params == "1" || params == "7") { feed_ime_key(KeyEvent::special(KeyCode::Home), seq); continue; }
                    if (params == "4" || params == "8") { feed_ime_key(KeyEvent::special(KeyCode::End), seq); continue; }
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
            // Ctrl+A..Ctrl+Z (e.g. Ctrl+C = 0x03, Ctrl+D = 0x04, Ctrl+L = 0x0C)
            const char base = static_cast<char>('a' + (b0 - 1));
            feed_ime_key(KeyEvent::ascii(base, kModCtrl), std::string_view(&ch, 1));
            continue;
        }

        feed_ime_key(KeyEvent::ascii(ch), std::string_view(&ch, 1));
    }

    if (reserve_row_ && status_bar_dirty_ &&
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

    struct sigaction sa_winch{}, old_winch{};
    sa_winch.sa_handler = handle_sigwinch;
    sigemptyset(&sa_winch.sa_mask);
    sa_winch.sa_flags = SA_RESTART;
    (void)::sigaction(SIGWINCH, &sa_winch, &old_winch);

    const pid_t child_pid = ::fork();
    if (child_pid < 0) {
        if (outer_is_tty) (void)::tcsetattr(in_fd, TCSANOW, &orig_termios);
        (void)::sigaction(SIGWINCH, &old_winch, nullptr);
        ::close(master_fd);
        return 1;
    }

    if (child_pid == 0) {
        // Child process: reset signal handlers & mask, acquire controlling TTY, and exec
        ::close(master_fd);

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
    if (reserve_row_) {
        queue_to_stdout("\x1b[?2004h\x1b[1;" + std::to_string(child_rows_) + "r");
        render_status_bar_to_buf();
    } else if (outer_is_tty) {
        queue_to_stdout("\x1b[?2004h");
    }

    bool outer_in_open = (in_fd >= 0);
    bool child_pty_open = true;
    constexpr std::size_t kBackpressureLimit = 65536;

    while (child_pty_open || (to_stdout_off_ < to_stdout_buf_.size())) {
        if (g_pty_sigwinch != 0) {
            g_pty_sigwinch = 0;
            update_window_size(master_fd, in_fd, out_fd, opts.reserve_status_row);
            if (reserve_row_) {
                status_bar_dirty_ = true;
                if (child_state_ == ChildStreamState::Ground && child_utf8_rem_ == 0) {
                    queue_to_stdout("\x1b" "7\x1b[1;" + std::to_string(child_rows_) + "r\x1b" "8");
                    render_status_bar_to_buf();
                }
            }
        }

        const std::size_t pending_to_child = to_child_buf_.size() - to_child_off_;
        const std::size_t pending_to_stdout = to_stdout_buf_.size() - to_stdout_off_;

        struct pollfd pfds[3]{};
        // Slot 0: outer_in_fd (read user keystrokes when to_child_buf < 64KB backpressure cap)
        pfds[0].fd = (outer_in_open && child_pty_open && pending_to_child < kBackpressureLimit) ? in_fd : -1;
        pfds[0].events = POLLIN;

        // Slot 1: master_fd (read child output when to_stdout_buf < 64KB; write pending to_child_buf)
        pfds[1].fd = child_pty_open ? master_fd : -1;
        pfds[1].events = static_cast<short>(
            ((pending_to_stdout < kBackpressureLimit) ? POLLIN : 0) |
            ((pending_to_child > 0) ? POLLOUT : 0));

        // Slot 2: outer_out_fd (flush pending to_stdout_buf in <= 4096B non-blocking chunks)
        pfds[2].fd = (pending_to_stdout > 0) ? out_fd : -1;
        pfds[2].events = POLLOUT;

        int timeout_ms = 2000;
        if (esc_pending_since_ms_ != 0) {
            const std::int64_t elapsed = monotonic_ms() - esc_pending_since_ms_;
            timeout_ms = static_cast<int>(std::max<std::int64_t>(0, 25 - elapsed));
        } else if (user_dict_.is_dirty()) {
            timeout_ms = 500;
        }

        const int prc = ::poll(pfds, 3, timeout_ms);
        if (prc < 0) {
            if (errno == EINTR) continue;
            break;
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
                // Raw ASCII burst paste detector: if IdleChinese, no pending ESC, and single read >= 4 non-ESC bytes,
                // pass burst straight through untouched so pasting URLs/code over SSH never triggers Chinese conversion!
                if (in_pending_.empty() && !in_bracketed_paste_ &&
                    session_.state() == SessionState::IdleChinese &&
                    chunk.size() >= 4 && chunk[0] != '\x1b' && chunk[0] != '\0' && chunk[0] != '\x1c') {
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
        } else if (esc_pending_since_ms_ != 0 && (monotonic_ms() - esc_pending_since_ms_) >= 25) {
            process_input_bytes(/*timeout_expired=*/true);
        }

        (void)user_dict_.flush_if_due(monotonic_ms(), 3000);
    }

    // Restore outer terminal state cleanly
    if (reserve_row_) {
        const std::string cleanup =
            "\x1b" "7\x1b[" + std::to_string(real_rows_) + ";1H\x1b[2K\x1b[1;" +
            std::to_string(real_rows_) + "r\x1b" "8\x1b[?7h\x1b[?25h\x1b[?2004l";
        (void)::write(out_fd, cleanup.data(), cleanup.size());
    } else if (outer_is_tty) {
        constexpr std::string_view kCleanup = "\x1b[?2004l";
        (void)::write(out_fd, kCleanup.data(), kCleanup.size());
    }

    if (outer_is_tty) {
        (void)::tcsetattr(in_fd, TCSANOW, &orig_termios);
    }
    (void)::sigaction(SIGWINCH, &old_winch, nullptr);
    ::close(master_fd);
    (void)user_dict_.flush();

    int wstatus = 0;
    while (::waitpid(child_pid, &wstatus, 0) < 0) {
        if (errno != EINTR) break;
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
