#pragma once

#include "core/config.hpp"
#include "core/dictionary.hpp"
#include "core/ime_session.hpp"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <string>
#include <string_view>
#include <vector>

namespace flypy {

struct PtyMasterSlave {
    int master_fd = -1;
    std::string slave_path;
};

// Allocates a non-blocking PTY master & unlocked /dev/pts/<N> slave path directly via /dev/ptmx
// (zero libutil / openpty / Linux 4.13+ TIOCGPTPEER dependency; works on Linux 2.6 / CentOS 7 3.10).
[[nodiscard]] std::expected<PtyMasterSlave, std::string>
allocate_pty_nosudo();

struct PtyShellOptions {
    std::vector<std::string> command_argv; // Empty = launch user $SHELL (fallback /bin/bash, /bin/sh)
    bool reserve_status_row = true;        // Reserve bottom line via TIOCSWINSZ (rows - 1) & DECSTBM
    int outer_in_fd = 0;                   // STDIN_FILENO (overridable in E2E test harness)
    int outer_out_fd = 1;                  // STDOUT_FILENO (overridable in E2E test harness)
};

class PtyShell {
public:
    PtyShell(const SystemDictionary& sys_dict,
             UserDictionary& user_dict,
             ImeConfig config);

    // Spawns child in PTY and runs bidirectional non-blocking poll() loop until child exits.
    // Returns exact child exit status (or 128 + signal).
    int run(const PtyShellOptions& opts = {});

private:
    enum class ChildStreamState : std::uint8_t {
        Ground = 0,
        Esc = 1,
        EscIntermediate = 2,
        Csi = 3,
        Osc = 4,
        OscEsc = 5,
        Dcs = 6,
        DcsEsc = 7,
    };

    void update_window_size(int master_fd, int outer_in_fd, int outer_out_fd, bool reserve_row);
    void filter_child_output(std::string_view chunk, bool reserve_row);
    void append_clamped_decstbm(std::string_view csi_params);
    void render_status_bar_to_buf();
    void flush_pending_resize_sequences();
    void complete_post_alt_restore();
    void process_input_bytes(bool timeout_expired);
    void feed_ime_key(const KeyEvent& kev, std::string_view raw_fallback_bytes);
    void queue_to_child(std::string_view bytes);
    void queue_to_stdout(std::string_view bytes);

    const SystemDictionary& sys_dict_;
    UserDictionary& user_dict_;
    ImeConfig config_;
    ImeSession session_;

    int real_rows_ = 24;
    int real_cols_ = 80;
    int child_rows_ = 23;
    bool reserve_row_ = true;

    // Non-blocking user-space ring/deque output buffers (prevent bidirectional PTY write deadlock!)
    std::string to_child_buf_;
    std::size_t to_child_off_ = 0;
    std::string to_stdout_buf_;
    std::size_t to_stdout_off_ = 0;

    // Input parser state (Bracketed Paste + OSC/DCS/APC terminal query replies + UTF-8 + CSI escape timeout)
    enum class InputCtrlStringState : std::uint8_t {
        None = 0,
        Body = 1,
        SawEsc = 2,
    };

    std::string in_pending_;
    std::int64_t esc_pending_since_ms_ = 0;
    bool in_bracketed_paste_ = false;
    bool maintain_outer_bracketed_paste_ = false;
    bool pending_enable_bracketed_paste_ = false;
    bool child_wants_bracketed_paste_ = false;
    bool child_in_alt_screen_ = false;
    bool alt_screen_resized_ = false;
    bool alt_screen_used_47_ = false;
    bool child_pushed_kitty_kbd_ = false;
    bool child_set_kitty_kbd_ = false;
    bool pending_post_alt_restore_ = false;
    std::int64_t post_alt_restore_since_ms_ = 0;
    InputCtrlStringState in_ctrl_str_state_ = InputCtrlStringState::None;
    std::int64_t in_ctrl_str_since_ms_ = 0;

    // Child output streaming UTF-8 & ANSI CSI state machine
    ChildStreamState child_state_ = ChildStreamState::Ground;
    int child_utf8_rem_ = 0;
    std::string child_esc_buf_;
    std::string child_csi_buf_;
    std::size_t child_str_len_ = 0;
    int last_painted_status_row_ = 0;
    int last_painted_status_cols_ = 0;
    int cols_at_last_paint_ = 0;
    int min_cols_since_paint_ = 0;
    int pending_alt_clear_row_ = 0;
    bool pending_primary_below_clear_ = false;
    bool pending_primary_cursor_clamp_ = false;
    bool pending_primary_shrink_to_unreserved_ = false;
    bool pending_decstbm_refresh_ = false;
    bool pending_decstbm_reset_ = false;
    bool status_bar_dirty_ = true;
};

} // namespace flypy
