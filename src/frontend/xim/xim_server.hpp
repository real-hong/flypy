#pragma once

#include "core/config.hpp"
#include "core/dictionary.hpp"
#include "core/ime_session.hpp"
#include "frontend/xim/x11_wire.hpp"
#include "frontend/xim/xim_protocol.hpp"
#include "ui/candidate_renderer.hpp"
#include "ui/font_engine.hpp"

#include <array>
#include <atomic>
#include <cstdint>
#include <expected>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>

namespace flypy {

class XimServer {
public:
    XimServer(const SystemDictionary& sys_dict,
              UserDictionary& user_dict,
              FontEngine& font_engine,
              ImeConfig config,
              std::string im_name = "flypy");
    ~XimServer();

    XimServer(const XimServer&) = delete;
    XimServer& operator=(const XimServer&) = delete;

    [[nodiscard]] std::expected<void, std::string>
    start(std::string_view display_str = {});

    // Processes all currently available X11 events without blocking
    void pump_events();

    // Runs blocking single-threaded poll() loop until `stop_flag` becomes true or X11 disconnects
    int run_event_loop(const std::atomic<bool>* external_stop_flag = nullptr);

    void shutdown() noexcept;

    [[nodiscard]] bool is_running() const noexcept { return running_; }
    [[nodiscard]] std::uint32_t server_window() const noexcept { return im_server_win_; }
    [[nodiscard]] std::uint32_t popup_window() const noexcept { return popup_win_; }
    [[nodiscard]] bool is_popup_mapped() const noexcept { return popup_mapped_; }

private:
    struct InputContextState {
        std::uint16_t icid = 0;
        std::uint16_t imid = 1;
        std::uint32_t input_style = xim::kXIMPreeditNothing | xim::kXIMStatusNothing;
        std::uint32_t client_win = 0;
        std::uint32_t focus_win = 0;
        int spot_x = 0;
        int spot_y = 0;
        int line_space = 22;
        bool has_spot = false;
        bool focused = false;

        // Hardware auto-repeat debounced bare-Shift tap detector
        bool shift_tap_armed = false;
        bool shift_autorepeated = false;
        std::uint8_t shift_keycode = 0;
        std::uint32_t shift_press_time = 0;
        std::uint32_t last_shift_release_time = 0;
        std::uint8_t last_shift_release_keycode = 0;

        std::unique_ptr<ImeSession> session;
    };

    struct ClientConnection {
        std::uint32_t client_comm_win = 0;
        std::uint32_t server_comm_win = 0;
        bool big_endian = false;
        bool use_utf8_string = false; // false = COMPOUND_TEXT (\x1b%G...\x1b%@), true = raw UTF8_STRING
        std::uint16_t imid = 1;
        std::uint16_t next_icid = 1;
        std::size_t s2c_atom_ring_idx = 0;
        std::unordered_map<std::uint16_t, InputContextState> ics;
    };

    bool register_xim_server_atoms();
    void unregister_xim_server_atoms() noexcept;

    void handle_x11_event(const std::array<std::uint8_t, 32>& ev);
    void handle_selection_request(const std::array<std::uint8_t, 32>& ev);
    void handle_client_message(const std::array<std::uint8_t, 32>& ev);
    void handle_destroy_notify(std::uint32_t destroyed_win);

    void dispatch_xim_stream(ClientConnection& conn, std::span<const std::uint8_t> stream);
    void handle_xim_packet(ClientConnection& conn, std::uint8_t major_op, std::uint8_t minor_op,
                           std::span<const std::uint8_t> body);

    void parse_ic_attributes(ClientConnection& conn, InputContextState& ic,
                             std::span<const std::uint8_t> attr_bytes);
    void handle_forward_event(ClientConnection& conn, std::span<const std::uint8_t> body);

    void send_xim_packet(ClientConnection& conn, std::span<const std::uint8_t> pkt);
    void send_xim_commit(ClientConnection& conn, std::uint16_t imid, std::uint16_t icid,
                         std::string_view utf8_text);
    void send_xim_sync_reply(ClientConnection& conn, std::uint16_t imid, std::uint16_t icid);

    void update_popup_for_ic(const InputContextState& ic);
    void redraw_popup();
    void hide_popup();

    const SystemDictionary& sys_dict_;
    UserDictionary& user_dict_;
    FontEngine& font_;
    CandidateRenderer renderer_;
    ImeConfig config_;
    std::string im_name_;

    X11WireClient x11_;
    bool running_ = false;

    std::uint32_t im_server_win_ = 0;
    std::uint32_t popup_win_ = 0;
    std::uint32_t popup_gc_ = 0;
    bool popup_mapped_ = false;
    std::uint32_t popup_owner_comm_win_ = 0;
    std::uint16_t popup_owner_icid_ = 0;
    RenderedFrame last_frame_{};

    // Cached X11 Atoms
    std::uint32_t atom_xim_servers_ = 0;
    std::uint32_t atom_server_name_ = 0;
    std::uint32_t atom_locales_ = 0;
    std::uint32_t atom_transport_ = 0;
    std::uint32_t atom_xim_xconnect_ = 0;
    std::uint32_t atom_xim_protocol_ = 0;
    std::array<std::uint32_t, 16> s2c_prop_atoms_{};

    // Keyed by `server_comm_win`
    std::unordered_map<std::uint32_t, ClientConnection> conns_by_server_win_;
    std::unordered_map<std::uint32_t, std::uint32_t> client_to_server_win_;
};

} // namespace flypy
