#pragma once

#include "ui/candidate_renderer.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace flypy {

// Core X11 constants (eliminating compile-time dependency on <X11/X.h> / libX11-devel)
inline constexpr std::uint32_t kX11None = 0;
inline constexpr std::uint32_t kXaAtom = 4;
inline constexpr std::uint32_t kXaWindow = 33;
inline constexpr std::uint32_t kXaString = 31;

inline constexpr std::uint8_t kX11PropModeReplace = 0;
inline constexpr std::uint8_t kX11PropModePrepend = 1;
inline constexpr std::uint8_t kX11PropModeAppend = 2;

inline constexpr std::uint32_t kX11KeyPressMask = (1u << 0);
inline constexpr std::uint32_t kX11KeyReleaseMask = (1u << 1);
inline constexpr std::uint32_t kX11ExposureMask = (1u << 15);
inline constexpr std::uint32_t kX11StructureNotifyMask = (1u << 17);
inline constexpr std::uint32_t kX11PropertyChangeMask = (1u << 22);

inline constexpr std::uint8_t kX11EventKeyPress = 2;
inline constexpr std::uint8_t kX11EventKeyRelease = 3;
inline constexpr std::uint8_t kX11EventExpose = 12;
inline constexpr std::uint8_t kX11EventDestroyNotify = 17;
inline constexpr std::uint8_t kX11EventConfigureNotify = 22;
inline constexpr std::uint8_t kX11EventPropertyNotify = 28;
inline constexpr std::uint8_t kX11EventSelectionClear = 29;
inline constexpr std::uint8_t kX11EventSelectionRequest = 30;
inline constexpr std::uint8_t kX11EventSelectionNotify = 31;
inline constexpr std::uint8_t kX11EventClientMessage = 33;
inline constexpr std::uint8_t kX11EventMappingNotify = 34;

// X11 modifier bits
inline constexpr std::uint16_t kX11ShiftMask = (1u << 0);
inline constexpr std::uint16_t kX11LockMask = (1u << 1);    // CapsLock
inline constexpr std::uint16_t kX11ControlMask = (1u << 2);
inline constexpr std::uint16_t kX11Mod1Mask = (1u << 3);    // Alt
inline constexpr std::uint16_t kX11Mod2Mask = (1u << 4);    // Typical NumLock
inline constexpr std::uint16_t kX11Mod3Mask = (1u << 5);
inline constexpr std::uint16_t kX11Mod4Mask = (1u << 6);    // Super
inline constexpr std::uint16_t kX11Mod5Mask = (1u << 7);

struct ParsedX11Display {
    std::string host;           // Empty or "unix" for local UNIX socket
    int display_num = 0;
    int screen_num = 0;
    bool use_unix_socket = true;
    bool is_loopback = true;    // True for unix socket, localhost, 127.0.0.1, ::1
};

struct XauthCookie {
    std::string name;           // e.g. "MIT-MAGIC-COOKIE-1"
    std::vector<std::uint8_t> data;
};

struct X11PropertyResult {
    std::uint32_t actual_type = 0;
    std::uint8_t format = 0;    // 0, 8, 16, or 32
    std::uint32_t bytes_after = 0;
    std::vector<std::uint8_t> data;
};

struct X11Geometry {
    int x = 0;
    int y = 0;
    int width = 0;
    int height = 0;
};

[[nodiscard]] std::expected<ParsedX11Display, std::string>
parse_x11_display(std::string_view display_str);

[[nodiscard]] std::optional<XauthCookie>
find_xauthority_cookie(const ParsedX11Display& disp,
                       std::string_view xauth_file_path = {},
                       std::string_view local_nodename_override = {});

class X11WireClient {
public:
    X11WireClient() = default;
    ~X11WireClient();

    X11WireClient(const X11WireClient&) = delete;
    X11WireClient& operator=(const X11WireClient&) = delete;

    [[nodiscard]] std::expected<void, std::string>
    connect_display(std::string_view display_str = {});

    void disconnect() noexcept;
    [[nodiscard]] bool is_connected() const noexcept { return fd_ >= 0; }
    [[nodiscard]] int fd() const noexcept { return fd_; }

    [[nodiscard]] std::uint32_t root_window() const noexcept { return root_window_; }
    [[nodiscard]] std::uint32_t root_visual() const noexcept { return root_visual_; }
    [[nodiscard]] std::uint8_t root_depth() const noexcept { return root_depth_; }
    [[nodiscard]] int screen_width() const noexcept { return screen_width_; }
    [[nodiscard]] int screen_height() const noexcept { return screen_height_; }
    void set_screen_size(int width, int height) noexcept {
        if (width > 0 && height > 0) {
            screen_width_ = width;
            screen_height_ = height;
        }
    }
    [[nodiscard]] const X11PixelFormatSpec& pixel_format() const noexcept { return pixel_format_; }
    [[nodiscard]] std::uint16_t numlock_mask() const noexcept { return numlock_mask_; }

    [[nodiscard]] std::uint32_t allocate_xid() noexcept;

    // Drains readable socket bytes and pops next 32-byte X11 wire event if available
    [[nodiscard]] bool poll_next_event(std::array<std::uint8_t, 32>& out_ev);
    [[nodiscard]] bool has_queued_events() const noexcept { return !event_queue_.empty(); }

    // Core X11 requests
    [[nodiscard]] std::uint32_t intern_atom(std::string_view name, bool only_if_exists = false);

    [[nodiscard]] std::expected<X11PropertyResult, std::string>
    get_property(std::uint32_t window, std::uint32_t property, std::uint32_t type,
                 std::uint32_t long_offset, std::uint32_t long_length, bool delete_prop);

    bool change_property(std::uint32_t window, std::uint32_t property, std::uint32_t type,
                         std::uint8_t format_bits, std::uint8_t mode,
                         std::span<const std::uint8_t> raw_data, std::uint32_t num_elements);

    bool delete_property(std::uint32_t window, std::uint32_t property);

    bool set_selection_owner(std::uint32_t owner_win, std::uint32_t selection_atom, std::uint32_t timestamp = 0);
    [[nodiscard]] std::uint32_t get_selection_owner(std::uint32_t selection_atom);

    bool send_event(std::uint32_t dest_win, bool propagate, std::uint32_t event_mask,
                    std::span<const std::uint8_t, 32> ev32);

    bool grab_server();
    bool ungrab_server();

    bool select_input(std::uint32_t window, std::uint32_t event_mask);

    [[nodiscard]] std::uint32_t create_popup_window(int x, int y, int width, int height,
                                                    bool override_redirect, std::uint32_t event_mask);
    bool destroy_window(std::uint32_t window);
    bool map_window(std::uint32_t window);
    bool unmap_window(std::uint32_t window);
    bool configure_window_above(std::uint32_t window, int x, int y, int width, int height);

    [[nodiscard]] std::uint32_t create_gc(std::uint32_t drawable);
    bool free_gc(std::uint32_t gc);

    bool put_image_zpixmap(std::uint32_t drawable, std::uint32_t gc,
                           int width, int height, int dst_x, int dst_y,
                           std::span<const std::uint8_t> zpixmap_data);

    [[nodiscard]] std::expected<X11Geometry, std::string>
    get_geometry(std::uint32_t drawable);

    [[nodiscard]] std::expected<std::pair<int, int>, std::string>
    translate_coordinates(std::uint32_t src_win, std::uint32_t dst_win, int src_x, int src_y);

    // Keyboard KeyCode + Modifiers -> X11 KeySym
    bool reload_keyboard_mapping();
    [[nodiscard]] std::uint32_t keycode_to_keysym(std::uint8_t keycode, std::uint16_t state) const noexcept;

private:
    [[nodiscard]] bool write_all(const void* buf, std::size_t len) noexcept;
    [[nodiscard]] bool read_exact(void* buf, std::size_t len) noexcept;
    [[nodiscard]] std::uint64_t send_request(std::span<const std::uint8_t> req_bytes);
    [[nodiscard]] std::expected<std::vector<std::uint8_t>, std::string>
    wait_for_reply(std::uint64_t expected_seq);

    int fd_ = -1;
    std::uint64_t seq_ = 0;

    std::uint32_t resource_id_base_ = 0;
    std::uint32_t resource_id_mask_ = 0;
    std::uint32_t next_xid_counter_ = 1;
    std::size_t max_request_bytes_ = 65536;

    std::uint32_t root_window_ = 0;
    std::uint32_t root_visual_ = 0;
    std::uint8_t root_depth_ = 24;
    int screen_width_ = 1920;
    int screen_height_ = 1080;
    X11PixelFormatSpec pixel_format_{};

    std::uint8_t min_keycode_ = 8;
    std::uint8_t max_keycode_ = 255;
    std::uint8_t keysyms_per_keycode_ = 0;
    std::vector<std::uint32_t> keysym_table_;
    std::uint16_t numlock_mask_ = kX11Mod2Mask;

    std::unordered_map<std::string, std::uint32_t> atom_cache_;
    std::deque<std::array<std::uint8_t, 32>> event_queue_;
};

} // namespace flypy
