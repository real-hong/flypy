#include "frontend/xim/xim_server.hpp"
#include "core/platform_nosudo.hpp"

#include <algorithm>
#include <cstring>
#include <poll.h>

namespace flypy {

namespace {

// Standard X11 KeySym constants (<X11/keysymdef.h>)
constexpr std::uint32_t kXK_BackSpace = 0xFF08u;
constexpr std::uint32_t kXK_Tab = 0xFF09u;
constexpr std::uint32_t kXK_Return = 0xFF0Du;
constexpr std::uint32_t kXK_Escape = 0xFF1Bu;
constexpr std::uint32_t kXK_Delete = 0xFFFFu;
constexpr std::uint32_t kXK_Home = 0xFF50u;
constexpr std::uint32_t kXK_Left = 0xFF51u;
constexpr std::uint32_t kXK_Up = 0xFF52u;
constexpr std::uint32_t kXK_Right = 0xFF53u;
constexpr std::uint32_t kXK_Down = 0xFF54u;
constexpr std::uint32_t kXK_Page_Up = 0xFF55u;
constexpr std::uint32_t kXK_Page_Down = 0xFF56u;
constexpr std::uint32_t kXK_End = 0xFF57u;
constexpr std::uint32_t kXK_KP_Space = 0xFF80u;
constexpr std::uint32_t kXK_KP_Tab = 0xFF89u;
constexpr std::uint32_t kXK_KP_Enter = 0xFF8Du;
constexpr std::uint32_t kXK_KP_Home = 0xFF95u;
constexpr std::uint32_t kXK_KP_Left = 0xFF96u;
constexpr std::uint32_t kXK_KP_Up = 0xFF97u;
constexpr std::uint32_t kXK_KP_Right = 0xFF98u;
constexpr std::uint32_t kXK_KP_Down = 0xFF99u;
constexpr std::uint32_t kXK_KP_Prior = 0xFF9Au;
constexpr std::uint32_t kXK_KP_Next = 0xFF9Bu;
constexpr std::uint32_t kXK_KP_End = 0xFF9Cu;
constexpr std::uint32_t kXK_KP_Delete = 0xFF9Fu;
constexpr std::uint32_t kXK_KP_Multiply = 0xFFAAu;
constexpr std::uint32_t kXK_KP_Add = 0xFFABu;
constexpr std::uint32_t kXK_KP_Separator = 0xFFACu;
constexpr std::uint32_t kXK_KP_Subtract = 0xFFADu;
constexpr std::uint32_t kXK_KP_Decimal = 0xFFAEu;
constexpr std::uint32_t kXK_KP_Divide = 0xFFAFu;
constexpr std::uint32_t kXK_KP_0 = 0xFFB0u;
constexpr std::uint32_t kXK_KP_9 = 0xFFB9u;
constexpr std::uint32_t kXK_KP_Equal = 0xFFBDu;
constexpr std::uint32_t kXK_Shift_L = 0xFFE1u;
constexpr std::uint32_t kXK_Shift_R = 0xFFE2u;

} // namespace

XimServer::XimServer(const SystemDictionary& sys_dict,
                     UserDictionary& user_dict,
                     FontEngine& font_engine,
                     ImeConfig config,
                     std::string im_name)
    : sys_dict_(sys_dict),
      user_dict_(user_dict),
      font_(font_engine),
      renderer_(font_engine),
      config_(std::move(config)),
      im_name_(std::move(im_name)) {
    font_.set_pixel_size(config_.font_pixel_size);
}

XimServer::~XimServer() {
    shutdown();
}

std::expected<void, std::string>
XimServer::start(std::string_view display_str) {
    shutdown();

    auto conn_res = x11_.connect_display(display_str);
    if (!conn_res) {
        return std::unexpected(conn_res.error());
    }

    im_server_win_ = x11_.create_popup_window(0, 0, 1, 1, /*override_redirect=*/true, 0);
    popup_win_ = x11_.create_popup_window(0, 0, 120, 48, /*override_redirect=*/true, kX11ExposureMask);
    if (im_server_win_ == 0 || popup_win_ == 0) {
        x11_.disconnect();
        return std::unexpected("Failed to create X11 server/popup windows");
    }
    popup_gc_ = x11_.create_gc(popup_win_);

    atom_xim_servers_ = x11_.intern_atom("XIM_SERVERS");
    atom_server_name_ = x11_.intern_atom("@server=" + im_name_);
    atom_locales_ = x11_.intern_atom("LOCALES");
    atom_transport_ = x11_.intern_atom("TRANSPORT");
    atom_xim_xconnect_ = x11_.intern_atom("_XIM_XCONNECT");
    atom_xim_protocol_ = x11_.intern_atom("_XIM_PROTOCOL");
    for (std::size_t i = 0; i < s2c_prop_atoms_.size(); ++i) {
        s2c_prop_atoms_[i] = x11_.intern_atom("_FLYPY_XIM_S2C_" + std::to_string(i));
    }

    // Track dynamic root screen resolution changes (XRandR / VNC resize)
    (void)x11_.select_input(x11_.root_window(), kX11StructureNotifyMask);

    if (!register_xim_server_atoms()) {
        shutdown();
        return std::unexpected("Another active '" + im_name_ + "' XIM server already owns @server=" + im_name_);
    }

    running_ = true;
    return {};
}

bool XimServer::register_xim_server_atoms() {
    (void)x11_.grab_server();

    const std::uint32_t cur_owner = x11_.get_selection_owner(atom_server_name_);
    if (cur_owner != kX11None && cur_owner != im_server_win_) {
        // Verify if cur_owner window still exists
        if (x11_.get_geometry(cur_owner).has_value()) {
            (void)x11_.ungrab_server();
            return false;
        }
    }

    (void)x11_.set_selection_owner(im_server_win_, atom_server_name_, 0);
    if (x11_.get_selection_owner(atom_server_name_) != im_server_win_) {
        (void)x11_.ungrab_server();
        return false;
    }

    // Read existing XIM_SERVERS on root window and MERGE (never clobber @server=ibus!)
    std::vector<std::uint32_t> server_atoms;
    const auto prop = x11_.get_property(x11_.root_window(), atom_xim_servers_, kXaAtom, 0, 1024, false);
    if (prop.has_value() && prop->actual_type == kXaAtom && prop->format == 32) {
        const std::size_t count = prop->data.size() / 4;
        for (std::size_t i = 0; i < count; ++i) {
            const std::uint32_t a = read_le<std::uint32_t>(prop->data.data() + i * 4);
            if (a != 0) server_atoms.push_back(a);
        }
    }

    if (std::find(server_atoms.begin(), server_atoms.end(), atom_server_name_) == server_atoms.end()) {
        server_atoms.push_back(atom_server_name_);
        std::vector<std::uint8_t> raw(server_atoms.size() * 4);
        for (std::size_t i = 0; i < server_atoms.size(); ++i) {
            write_le<std::uint32_t>(raw.data() + i * 4, server_atoms[i]);
        }
        (void)x11_.change_property(x11_.root_window(), atom_xim_servers_, kXaAtom, 32,
                                   kX11PropModeReplace, raw, static_cast<std::uint32_t>(server_atoms.size()));
    }

    (void)x11_.ungrab_server();
    return true;
}

void XimServer::unregister_xim_server_atoms() noexcept {
    if (!x11_.is_connected() || atom_xim_servers_ == 0 || atom_server_name_ == 0) return;

    (void)x11_.grab_server();
    if (x11_.get_selection_owner(atom_server_name_) == im_server_win_) {
        (void)x11_.set_selection_owner(kX11None, atom_server_name_, 0);
    }

    const auto prop = x11_.get_property(x11_.root_window(), atom_xim_servers_, kXaAtom, 0, 1024, false);
    if (prop.has_value() && prop->actual_type == kXaAtom && prop->format == 32) {
        std::vector<std::uint32_t> kept;
        const std::size_t count = prop->data.size() / 4;
        for (std::size_t i = 0; i < count; ++i) {
            const std::uint32_t a = read_le<std::uint32_t>(prop->data.data() + i * 4);
            if (a != 0 && a != atom_server_name_) {
                kept.push_back(a);
            }
        }
        std::vector<std::uint8_t> raw(kept.size() * 4);
        for (std::size_t i = 0; i < kept.size(); ++i) {
            write_le<std::uint32_t>(raw.data() + i * 4, kept[i]);
        }
        (void)x11_.change_property(x11_.root_window(), atom_xim_servers_, kXaAtom, 32,
                                   kX11PropModeReplace, raw, static_cast<std::uint32_t>(kept.size()));
    }
    (void)x11_.ungrab_server();
}

void XimServer::shutdown() noexcept {
    if (running_ && x11_.is_connected()) {
        unregister_xim_server_atoms();
        for (const auto& [swin, _conn] : conns_by_server_win_) {
            (void)x11_.destroy_window(swin);
        }
        if (popup_gc_ != 0) (void)x11_.free_gc(popup_gc_);
        if (popup_win_ != 0) (void)x11_.destroy_window(popup_win_);
        if (im_server_win_ != 0) (void)x11_.destroy_window(im_server_win_);
        // Flush pending requests briefly via get_selection_owner sync roundtrip
        (void)x11_.get_selection_owner(atom_xim_servers_);
    }
    conns_by_server_win_.clear();
    client_to_server_win_.clear();
    popup_gc_ = 0;
    popup_win_ = 0;
    im_server_win_ = 0;
    popup_mapped_ = false;
    running_ = false;
    x11_.disconnect();
    (void)user_dict_.flush();
}

void XimServer::pump_events() {
    std::array<std::uint8_t, 32> ev{};
    while (x11_.poll_next_event(ev)) {
        handle_x11_event(ev);
    }
}

int XimServer::run_event_loop(const std::atomic<bool>* external_stop_flag) {
    while (running_ && x11_.is_connected()) {
        if (external_stop_flag != nullptr && external_stop_flag->load()) {
            break;
        }
        pump_events();
        if (!running_ || !x11_.is_connected()) break;

        struct pollfd pfd{.fd = x11_.fd(), .events = POLLIN, .revents = 0};
        const int timeout_ms = user_dict_.is_dirty() ? 500 : 2000;
        const int rc = ::poll(&pfd, 1, timeout_ms);
        if (rc > 0 && (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0 && (pfd.revents & POLLIN) == 0) {
            break;
        }
        (void)user_dict_.flush_if_due(monotonic_ms(), 3000);
    }
    shutdown();
    return 0;
}

void XimServer::handle_x11_event(const std::array<std::uint8_t, 32>& ev) {
    const std::uint8_t code = static_cast<std::uint8_t>(ev[0] & 0x7Fu);
    switch (code) {
        case kX11EventSelectionRequest:
            handle_selection_request(ev);
            break;
        case kX11EventClientMessage:
            handle_client_message(ev);
            break;
        case kX11EventExpose: {
            const std::uint32_t win = read_le<std::uint32_t>(ev.data() + 4);
            const std::uint16_t count = read_le<std::uint16_t>(ev.data() + 16);
            if (win == popup_win_ && count == 0 && popup_mapped_) {
                redraw_popup();
            }
            break;
        }
        case kX11EventDestroyNotify: {
            const std::uint32_t destroyed_win = read_le<std::uint32_t>(ev.data() + 8);
            handle_destroy_notify(destroyed_win);
            break;
        }
        case kX11EventConfigureNotify: {
            const std::uint32_t cfg_win = read_le<std::uint32_t>(ev.data() + 8);
            if (cfg_win == x11_.root_window()) {
                const int w = read_le<std::uint16_t>(ev.data() + 20);
                const int h = read_le<std::uint16_t>(ev.data() + 22);
                x11_.set_screen_size(w, h);
            }
            break;
        }
        case kX11EventMappingNotify: {
            (void)x11_.reload_keyboard_mapping();
            break;
        }
        case kX11EventSelectionClear: {
            const std::uint32_t sel = read_le<std::uint32_t>(ev.data() + 12);
            if (sel == atom_server_name_) {
                running_ = false;
            }
            break;
        }
        default:
            break;
    }
}

void XimServer::handle_selection_request(const std::array<std::uint8_t, 32>& ev) {
    const std::uint32_t time = read_le<std::uint32_t>(ev.data() + 4);
    const std::uint32_t requestor = read_le<std::uint32_t>(ev.data() + 12);
    const std::uint32_t selection = read_le<std::uint32_t>(ev.data() + 16);
    const std::uint32_t target = read_le<std::uint32_t>(ev.data() + 20);
    std::uint32_t property = read_le<std::uint32_t>(ev.data() + 24);

    // ICCCM legacy compatibility: if client passed property == None, use target!
    if (property == kX11None) {
        property = target;
    }

    std::uint32_t reply_prop = kX11None;
    if (selection == atom_server_name_) {
        if (target == atom_locales_) {
            // MUST start with "@locale=" per libX11 _XimCheckLocaleName!
            constexpr std::string_view kLocales =
                "@locale=zh_CN.UTF-8,zh_CN.utf8,zh_CN.GB18030,zh_CN.GBK,zh_CN,zh,"
                "en_US.UTF-8,en_US.utf8,en_US,en,C.UTF-8,C,POSIX";
            const auto bytes = std::span<const std::uint8_t>(
                reinterpret_cast<const std::uint8_t*>(kLocales.data()), kLocales.size());
            (void)x11_.change_property(requestor, property, target, 8, kX11PropModeReplace,
                                       bytes, static_cast<std::uint32_t>(bytes.size()));
            reply_prop = property;
        } else if (target == atom_transport_) {
            constexpr std::string_view kTransport = "@transport=X/";
            const auto bytes = std::span<const std::uint8_t>(
                reinterpret_cast<const std::uint8_t*>(kTransport.data()), kTransport.size());
            (void)x11_.change_property(requestor, property, target, 8, kX11PropModeReplace,
                                       bytes, static_cast<std::uint32_t>(bytes.size()));
            reply_prop = property;
        }
    }

    std::array<std::uint8_t, 32> notify{};
    notify[0] = kX11EventSelectionNotify;
    write_le<std::uint32_t>(notify.data() + 4, time);
    write_le<std::uint32_t>(notify.data() + 8, requestor);
    write_le<std::uint32_t>(notify.data() + 12, selection);
    write_le<std::uint32_t>(notify.data() + 16, target);
    write_le<std::uint32_t>(notify.data() + 20, reply_prop);
    (void)x11_.send_event(requestor, false, 0, notify);
}

void XimServer::handle_destroy_notify(std::uint32_t destroyed_win) {
    auto it = client_to_server_win_.find(destroyed_win);
    if (it == client_to_server_win_.end()) return;

    const std::uint32_t swin = it->second;
    client_to_server_win_.erase(it);
    if (popup_owner_comm_win_ == swin) {
        hide_popup();
    }
    conns_by_server_win_.erase(swin);
    (void)x11_.destroy_window(swin);
}

void XimServer::handle_client_message(const std::array<std::uint8_t, 32>& ev) {
    const std::uint8_t format = ev[1];
    const std::uint32_t win = read_le<std::uint32_t>(ev.data() + 4);
    const std::uint32_t msg_type = read_le<std::uint32_t>(ev.data() + 8);

    if (msg_type == atom_xim_xconnect_ && win == im_server_win_) {
        const std::uint32_t client_win = read_le<std::uint32_t>(ev.data() + 12);
        if (client_win == 0) return;

        const std::uint32_t server_comm = x11_.create_popup_window(0, 0, 1, 1, true, 0);
        if (server_comm == 0) return;

        // Track DestroyNotify on client_win so crashed clients don't leak ICs or orphan popups!
        (void)x11_.select_input(client_win, kX11StructureNotifyMask);

        ClientConnection conn;
        conn.client_comm_win = client_win;
        conn.server_comm_win = server_comm;
        conns_by_server_win_.emplace(server_comm, std::move(conn));
        client_to_server_win_[client_win] = server_comm;

        std::array<std::uint8_t, 32> reply{};
        reply[0] = kX11EventClientMessage;
        reply[1] = 32;
        write_le<std::uint32_t>(reply.data() + 4, client_win);
        write_le<std::uint32_t>(reply.data() + 8, atom_xim_xconnect_);
        write_le<std::uint32_t>(reply.data() + 12, server_comm);
        write_le<std::uint32_t>(reply.data() + 16, 0);  // transport major = 0
        write_le<std::uint32_t>(reply.data() + 20, 0);  // transport minor = 0
        write_le<std::uint32_t>(reply.data() + 24, 20); // inline dividing size = 20 bytes
        (void)x11_.send_event(client_win, false, 0, reply);
        return;
    }

    if (msg_type == atom_xim_protocol_) {
        auto it = conns_by_server_win_.find(win);
        if (it == conns_by_server_win_.end()) return;
        ClientConnection& conn = it->second;

        if (format == 8) {
            dispatch_xim_stream(conn, std::span<const std::uint8_t>(ev.data() + 12, 20));
        } else if (format == 32) {
            const std::uint32_t prop_atom = read_le<std::uint32_t>(ev.data() + 16);
            if (prop_atom == 0) return;
            // Read ENTIRE appended property payload (up to 256 KB) with delete_prop = true and
            // dispatch ALL concatenated XIM packets in prop->data so back-to-back PropModeAppend
            // packets (e.g. rapid 44B XIM_FORWARD_EVENT KeyPress + KeyRelease) are never dropped!
            const auto prop = x11_.get_property(win, prop_atom, 0, 0, 65536, true);
            if (prop.has_value() && !prop->data.empty()) {
                dispatch_xim_stream(conn, std::span<const std::uint8_t>(prop->data.data(), prop->data.size()));
            }
        }
    }
}

void XimServer::dispatch_xim_stream(ClientConnection& conn, std::span<const std::uint8_t> stream) {
    std::size_t off = 0;
    while (off + 4 <= stream.size()) {
        const std::uint8_t major_op = stream[off + 0];
        const std::uint8_t minor_op = stream[off + 1];
        if (major_op == 0) break; // Zero-padding in 20-byte inline ClientMessage

        // Peek byte 4 ('B'=0x42 / 'l'=0x6c) on XIM_CONNECT BEFORE reading 2-byte header length!
        if (major_op == xim::kXimConnect && off + 5 <= stream.size()) {
            conn.big_endian = (stream[off + 4] == 0x42u);
        }

        const std::uint16_t words = conn.big_endian
                                        ? read_be<std::uint16_t>(stream.data() + off + 2)
                                        : read_le<std::uint16_t>(stream.data() + off + 2);
        const std::size_t body_len = static_cast<std::size_t>(words) * 4u;
        if (off + 4 + body_len > stream.size()) {
            break;
        }

        handle_xim_packet(conn, major_op, minor_op, stream.subspan(off + 4, body_len));
        off += 4 + body_len;
        // For 20B inline ClientMessage, stop after single packet
        if (stream.size() == 20) break;
    }
}

void XimServer::send_xim_packet(ClientConnection& conn, std::span<const std::uint8_t> pkt) {
    if (pkt.empty() || conn.client_comm_win == 0) return;

    if (pkt.size() <= 20) {
        std::array<std::uint8_t, 32> ev{};
        ev[0] = kX11EventClientMessage;
        ev[1] = 8;
        write_le<std::uint32_t>(ev.data() + 4, conn.client_comm_win);
        write_le<std::uint32_t>(ev.data() + 8, atom_xim_protocol_);
        std::memcpy(ev.data() + 12, pkt.data(), pkt.size());
        (void)x11_.send_event(conn.client_comm_win, false, 0, ev);
        return;
    }

    // > 20B: Use 16-slot rotating property atom ring so consecutive large replies never overwrite!
    const std::uint32_t prop_atom = s2c_prop_atoms_[conn.s2c_atom_ring_idx++ & 15u];
    (void)x11_.change_property(conn.client_comm_win, prop_atom, kXaString, 8,
                               kX11PropModeReplace, pkt, static_cast<std::uint32_t>(pkt.size()));

    std::array<std::uint8_t, 32> ev{};
    ev[0] = kX11EventClientMessage;
    ev[1] = 32;
    write_le<std::uint32_t>(ev.data() + 4, conn.client_comm_win);
    write_le<std::uint32_t>(ev.data() + 8, atom_xim_protocol_);
    write_le<std::uint32_t>(ev.data() + 12, static_cast<std::uint32_t>(pkt.size()));
    write_le<std::uint32_t>(ev.data() + 16, prop_atom);
    (void)x11_.send_event(conn.client_comm_win, false, 0, ev);
}

void XimServer::send_xim_commit(ClientConnection& conn, std::uint16_t imid, std::uint16_t icid,
                                std::string_view utf8_text) {
    std::vector<std::uint8_t> encoded;
    if (conn.use_utf8_string) {
        encoded.assign(reinterpret_cast<const std::uint8_t*>(utf8_text.data()),
                       reinterpret_cast<const std::uint8_t*>(utf8_text.data()) + utf8_text.size());
    } else {
        encoded = xim::encode_compound_text_utf8(utf8_text);
    }

    xim::XimWriter w(conn.big_endian);
    w.put_u16(imid);
    w.put_u16(icid);
    w.put_u16(xim::kXimLookupChars); // Do NOT set kXimSynchronous here; send SYNC_REPLY when needed
    w.put_u16(static_cast<std::uint16_t>(encoded.size()));
    w.put_bytes(encoded);
    w.pad_to_4();
    send_xim_packet(conn, w.finalize_packet(xim::kXimCommit, 0));
}

void XimServer::send_xim_sync_reply(ClientConnection& conn, std::uint16_t imid, std::uint16_t icid) {
    xim::XimWriter w(conn.big_endian);
    w.put_u16(imid);
    w.put_u16(icid);
    send_xim_packet(conn, w.finalize_packet(xim::kXimSyncReply, 0));
}

void XimServer::parse_ic_attributes(ClientConnection& conn, InputContextState& ic,
                                    std::span<const std::uint8_t> attr_bytes) {
    xim::XimReader r(attr_bytes, conn.big_endian);
    while (r.remaining() >= 4) {
        std::uint16_t attr_id = 0;
        std::uint16_t val_len = 0;
        if (!r.get_u16(attr_id) || !r.get_u16(val_len)) break;
        std::span<const std::uint8_t> val;
        if (!r.get_span(val_len, val)) break;
        (void)r.skip(xim::xim_pad4(val_len));

        xim::XimReader vr(val, conn.big_endian);
        switch (attr_id) {
            case xim::kIcAttrInputStyle: {
                std::uint32_t st = 0;
                if (vr.get_u32(st)) ic.input_style = st;
                break;
            }
            case xim::kIcAttrClientWindow: {
                std::uint32_t w = 0;
                if (vr.get_u32(w)) ic.client_win = w;
                break;
            }
            case xim::kIcAttrFocusWindow: {
                std::uint32_t w = 0;
                if (vr.get_u32(w)) ic.focus_win = w;
                break;
            }
            case xim::kIcAttrSpotLocation: {
                std::int16_t sx = 0, sy = 0;
                if (vr.get_i16(sx) && vr.get_i16(sy)) {
                    ic.spot_x = sx;
                    ic.spot_y = sy;
                    ic.has_spot = true;
                }
                break;
            }
            case xim::kIcAttrLineSpace: {
                std::uint32_t ls = 0;
                if (vr.get_u32(ls) && ls > 4 && ls < 200) {
                    ic.line_space = static_cast<int>(ls);
                }
                break;
            }
            case xim::kIcAttrPreeditAttributes:
            case xim::kIcAttrStatusAttributes: {
                // Recurse into nested attribute list!
                parse_ic_attributes(conn, ic, val);
                break;
            }
            default:
                break;
        }
    }
}

void XimServer::handle_xim_packet(ClientConnection& conn, std::uint8_t major_op,
                                  std::uint8_t /*minor_op*/,
                                  std::span<const std::uint8_t> body) {
    xim::XimReader r(body, conn.big_endian);

    switch (major_op) {
        case xim::kXimConnect: {
            xim::XimWriter w(conn.big_endian);
            w.put_u16(1); // major = 1
            w.put_u16(0); // minor = 0
            send_xim_packet(conn, w.finalize_packet(xim::kXimConnectReply));
            break;
        }
        case xim::kXimDisconnect: {
            xim::XimWriter w(conn.big_endian);
            send_xim_packet(conn, w.finalize_packet(xim::kXimDisconnectReply));
            if (popup_owner_comm_win_ == conn.server_comm_win) {
                hide_popup();
            }
            conn.ics.clear();
            break;
        }
        case xim::kXimOpen: {
            send_xim_packet(conn, xim::build_xim_open_reply_packet(conn.imid, conn.big_endian));
            break;
        }
        case xim::kXimClose: {
            std::uint16_t imid = conn.imid;
            (void)r.get_u16(imid);
            if (popup_owner_comm_win_ == conn.server_comm_win) {
                hide_popup();
            }
            conn.ics.clear();
            xim::XimWriter w(conn.big_endian);
            w.put_u16(imid);
            w.put_u16(0);
            send_xim_packet(conn, w.finalize_packet(xim::kXimCloseReply));
            break;
        }
        case xim::kXimQueryExtension: {
            std::uint16_t imid = conn.imid;
            (void)r.get_u16(imid);
            xim::XimWriter w(conn.big_endian);
            w.put_u16(imid);
            w.put_u16(0); // 0 extensions
            send_xim_packet(conn, w.finalize_packet(xim::kXimQueryExtensionReply));
            break;
        }
        case xim::kXimEncodingNegotiation: {
            std::uint16_t imid = conn.imid;
            std::uint16_t list_bytes = 0;
            if (!r.get_u16(imid) || !r.get_u16(list_bytes)) break;
            std::span<const std::uint8_t> names_sp;
            std::int16_t chosen_idx = 0;
            conn.use_utf8_string = false;

            if (r.get_span(list_bytes, names_sp)) {
                std::size_t p = 0;
                std::int16_t idx = 0;
                std::int16_t ctext_idx = -1;
                std::int16_t utf8_idx = -1;
                while (p < names_sp.size()) {
                    const std::uint8_t slen = names_sp[p++];
                    if (p + slen > names_sp.size()) break;
                    const std::string_view sv(reinterpret_cast<const char*>(names_sp.data() + p), slen);
                    if (sv == "COMPOUND_TEXT" && ctext_idx < 0) ctext_idx = idx;
                    if (sv == "UTF8_STRING" && utf8_idx < 0) utf8_idx = idx;
                    p += slen;
                    ++idx;
                }
                if (ctext_idx >= 0) {
                    chosen_idx = ctext_idx;
                    conn.use_utf8_string = false;
                } else if (utf8_idx >= 0) {
                    chosen_idx = utf8_idx;
                    conn.use_utf8_string = true;
                }
            }

            xim::XimWriter w(conn.big_endian);
            w.put_u16(imid);
            w.put_u16(0); // category = 0 (encoding by name)
            w.put_i16(chosen_idx);
            w.put_u16(0);
            send_xim_packet(conn, w.finalize_packet(xim::kXimEncodingNegotiationReply));
            break;
        }
        case xim::kXimSetImValues: {
            std::uint16_t imid = conn.imid;
            (void)r.get_u16(imid);
            xim::XimWriter w(conn.big_endian);
            w.put_u16(imid);
            w.put_u16(0);
            send_xim_packet(conn, w.finalize_packet(xim::kXimSetImValuesReply));
            break;
        }
        case xim::kXimGetImValues: {
            std::uint16_t imid = conn.imid;
            std::uint16_t ids_bytes = 0;
            if (!r.get_u16(imid) || !r.get_u16(ids_bytes)) break;

            xim::XimWriter attr_w(conn.big_endian);
            for (std::uint16_t k = 0; k + 2 <= ids_bytes; k += 2) {
                std::uint16_t aid = 0;
                if (!r.get_u16(aid)) break;
                if (aid == xim::kImAttrQueryInputStyle) {
                    attr_w.put_u16(xim::kImAttrQueryInputStyle);
                    attr_w.put_u16(12); // 2 count + 2 pad + 2 * 4B styles = 12B
                    attr_w.put_u16(2);
                    attr_w.put_u16(0);
                    // 1st: Over-the-Spot (PreeditPosition) so GTK/Qt/xterm report XNSpotLocation!
                    attr_w.put_u32(xim::kXIMPreeditPosition | xim::kXIMStatusNothing);
                    // 2nd: Root-window (PreeditNothing) fallback for plain Xlib apps without XFontSet
                    attr_w.put_u32(xim::kXIMPreeditNothing | xim::kXIMStatusNothing);
                }
            }

            xim::XimWriter w(conn.big_endian);
            w.put_u16(imid);
            w.put_u16(static_cast<std::uint16_t>(attr_w.body().size()));
            w.put_bytes(attr_w.body());
            send_xim_packet(conn, w.finalize_packet(xim::kXimGetImValuesReply));
            break;
        }
        case xim::kXimCreateIc: {
            std::uint16_t imid = conn.imid;
            std::uint16_t attr_len = 0;
            if (!r.get_u16(imid) || !r.get_u16(attr_len)) break;
            std::span<const std::uint8_t> attr_sp;
            (void)r.get_span(std::min<std::size_t>(attr_len, r.remaining()), attr_sp);

            const std::uint16_t icid = conn.next_icid++;
            InputContextState ic;
            ic.icid = icid;
            ic.imid = imid;
            ic.session = std::make_unique<ImeSession>(sys_dict_, &user_dict_, config_);
            parse_ic_attributes(conn, ic, attr_sp);
            conn.ics.emplace(icid, std::move(ic));

            // 1. Reply with XIM_CREATE_IC_REPLY (51)
            {
                xim::XimWriter w(conn.big_endian);
                w.put_u16(imid);
                w.put_u16(icid);
                send_xim_packet(conn, w.finalize_packet(xim::kXimCreateIcReply));
            }
            // 2. Proactively push XIM_SET_EVENT_MASK (37) — mandatory for real libX11.so.6 XFilterEvent!
            {
                xim::XimWriter w(conn.big_endian);
                w.put_u16(imid);
                w.put_u16(icid);
                w.put_u32(kX11KeyPressMask | kX11KeyReleaseMask); // forward_event_mask
                w.put_u32(kX11KeyPressMask);                     // synchronous_event_mask
                send_xim_packet(conn, w.finalize_packet(xim::kXimSetEventMask));
            }
            break;
        }
        case xim::kXimDestroyIc: {
            std::uint16_t imid = conn.imid, icid = 0;
            if (!r.get_u16(imid) || !r.get_u16(icid)) break;
            if (popup_owner_comm_win_ == conn.server_comm_win && popup_owner_icid_ == icid) {
                hide_popup();
            }
            conn.ics.erase(icid);

            xim::XimWriter w(conn.big_endian);
            w.put_u16(imid);
            w.put_u16(icid);
            send_xim_packet(conn, w.finalize_packet(xim::kXimDestroyIcReply));
            break;
        }
        case xim::kXimSetIcValues: {
            std::uint16_t imid = conn.imid, icid = 0, attr_len = 0, pad = 0;
            if (!r.get_u16(imid) || !r.get_u16(icid) || !r.get_u16(attr_len) || !r.get_u16(pad)) break;
            std::span<const std::uint8_t> attr_sp;
            (void)r.get_span(std::min<std::size_t>(attr_len, r.remaining()), attr_sp);

            if (auto it = conn.ics.find(icid); it != conn.ics.end()) {
                it->second.shift_tap_armed = false;
                parse_ic_attributes(conn, it->second, attr_sp);
                if (popup_mapped_ && popup_owner_comm_win_ == conn.server_comm_win && popup_owner_icid_ == icid) {
                    update_popup_for_ic(it->second);
                }
            }

            xim::XimWriter w(conn.big_endian);
            w.put_u16(imid);
            w.put_u16(icid);
            send_xim_packet(conn, w.finalize_packet(xim::kXimSetIcValuesReply));
            break;
        }
        case xim::kXimGetIcValues: {
            std::uint16_t imid = conn.imid, icid = 0, ids_bytes = 0;
            if (!r.get_u16(imid) || !r.get_u16(icid) || !r.get_u16(ids_bytes)) break;

            const InputContextState* ic_ptr = nullptr;
            if (auto it = conn.ics.find(icid); it != conn.ics.end()) {
                ic_ptr = &it->second;
            }

            std::vector<std::uint16_t> req_ids;
            for (std::uint16_t k = 0; k + 2 <= ids_bytes; k += 2) {
                std::uint16_t aid = 0;
                if (!r.get_u16(aid)) break;
                req_ids.push_back(aid);
            }

            auto write_single_ic_attr = [&](xim::XimWriter& out_w, std::uint16_t aid) {
                switch (aid) {
                    case xim::kIcAttrFilterEvents:
                        out_w.put_u16(aid);
                        out_w.put_u16(4);
                        out_w.put_u32(kX11KeyPressMask | kX11KeyReleaseMask);
                        break;
                    case xim::kIcAttrInputStyle:
                        out_w.put_u16(aid);
                        out_w.put_u16(4);
                        out_w.put_u32(ic_ptr ? ic_ptr->input_style
                                             : (xim::kXIMPreeditNothing | xim::kXIMStatusNothing));
                        break;
                    case xim::kIcAttrClientWindow:
                        out_w.put_u16(aid);
                        out_w.put_u16(4);
                        out_w.put_u32(ic_ptr ? ic_ptr->client_win : 0u);
                        break;
                    case xim::kIcAttrFocusWindow:
                        out_w.put_u16(aid);
                        out_w.put_u16(4);
                        out_w.put_u32(ic_ptr ? ic_ptr->focus_win : 0u);
                        break;
                    case xim::kIcAttrSpotLocation:
                        out_w.put_u16(aid);
                        out_w.put_u16(4);
                        out_w.put_i16(static_cast<std::int16_t>(ic_ptr ? ic_ptr->spot_x : 0));
                        out_w.put_i16(static_cast<std::int16_t>(ic_ptr ? ic_ptr->spot_y : 0));
                        break;
                    case xim::kIcAttrResetState:
                    case xim::kIcAttrPreeditState:
                        out_w.put_u16(aid);
                        out_w.put_u16(4);
                        out_w.put_u32(1u);
                        break;
                    default:
                        break;
                }
            };

            xim::XimWriter attr_w(conn.big_endian);
            for (std::size_t i = 0; i < req_ids.size(); ++i) {
                const std::uint16_t aid = req_ids[i];
                if (aid == xim::kIcAttrPreeditAttributes || aid == xim::kIcAttrStatusAttributes) {
                    xim::XimWriter nest_w(conn.big_endian);
                    ++i;
                    while (i < req_ids.size() && req_ids[i] != xim::kIcAttrSeparator) {
                        write_single_ic_attr(nest_w, req_ids[i]);
                        ++i;
                    }
                    attr_w.put_u16(aid);
                    attr_w.put_u16(static_cast<std::uint16_t>(nest_w.body().size()));
                    attr_w.put_bytes(nest_w.body());
                } else if (aid != xim::kIcAttrSeparator) {
                    write_single_ic_attr(attr_w, aid);
                }
            }

            xim::XimWriter w(conn.big_endian);
            w.put_u16(imid);
            w.put_u16(icid);
            w.put_u16(static_cast<std::uint16_t>(attr_w.body().size()));
            w.put_u16(0); // 2B unused pad in XIM_GET_IC_VALUES_REPLY!
            w.put_bytes(attr_w.body());
            send_xim_packet(conn, w.finalize_packet(xim::kXimGetIcValuesReply));
            break;
        }
        case xim::kXimSetIcFocus: {
            std::uint16_t imid = conn.imid, icid = 0;
            if (!r.get_u16(imid) || !r.get_u16(icid)) break;
            if (auto it = conn.ics.find(icid); it != conn.ics.end()) {
                it->second.focused = true;
                it->second.shift_tap_armed = false;
                popup_owner_comm_win_ = conn.server_comm_win;
                popup_owner_icid_ = icid;
                update_popup_for_ic(it->second);
            }
            break;
        }
        case xim::kXimUnsetIcFocus: {
            std::uint16_t imid = conn.imid, icid = 0;
            if (!r.get_u16(imid) || !r.get_u16(icid)) break;
            if (auto it = conn.ics.find(icid); it != conn.ics.end()) {
                it->second.focused = false;
                it->second.shift_tap_armed = false;
            }
            if (popup_owner_comm_win_ == conn.server_comm_win && popup_owner_icid_ == icid) {
                hide_popup();
            }
            break;
        }
        case xim::kXimResetIc: {
            std::uint16_t imid = conn.imid, icid = 0;
            if (!r.get_u16(imid) || !r.get_u16(icid)) break;
            if (auto it = conn.ics.find(icid); it != conn.ics.end()) {
                it->second.shift_tap_armed = false;
                it->second.session->reset_composition();
            }
            if (popup_owner_comm_win_ == conn.server_comm_win && popup_owner_icid_ == icid) {
                hide_popup();
            }
            // Must reply synchronously with XIM_RESET_IC_REPLY (65) or GTK/Qt deadlocks on mouse click!
            xim::XimWriter w(conn.big_endian);
            w.put_u16(imid);
            w.put_u16(icid);
            w.put_u16(0); // 0 bytes uncommitted preedit returned
            w.put_u16(0);
            send_xim_packet(conn, w.finalize_packet(xim::kXimResetIcReply));
            break;
        }
        case xim::kXimSync: {
            std::uint16_t imid = conn.imid, icid = 0;
            if (!r.get_u16(imid) || !r.get_u16(icid)) break;
            send_xim_sync_reply(conn, imid, icid);
            break;
        }
        case xim::kXimForwardEvent: {
            handle_forward_event(conn, body);
            break;
        }
        default:
            break;
    }
}

void XimServer::handle_forward_event(ClientConnection& conn, std::span<const std::uint8_t> body) {
    if (body.size() < 40) return;
    xim::XimReader r(body, conn.big_endian);
    std::uint16_t imid = 0, icid = 0, flag = 0, serial = 0;
    if (!r.get_u16(imid) || !r.get_u16(icid) || !r.get_u16(flag) || !r.get_u16(serial)) return;
    std::span<const std::uint8_t> xev;
    if (!r.get_span(32, xev)) return;

    const bool need_sync_reply = ((flag & xim::kXimSynchronous) != 0);

    auto forward_back_unconsumed = [&]() {
        xim::XimWriter w(conn.big_endian);
        w.put_u16(imid);
        w.put_u16(icid);
        w.put_u16(0); // flag = 0 (async return to client)
        w.put_u16(serial);
        w.put_bytes(xev);
        send_xim_packet(conn, w.finalize_packet(xim::kXimForwardEvent));
        if (need_sync_reply) {
            send_xim_sync_reply(conn, imid, icid);
        }
    };

    auto it = conn.ics.find(icid);
    if (it == conn.ics.end()) {
        forward_back_unconsumed();
        return;
    }
    InputContextState& ic = it->second;

    const std::uint8_t ev_type = static_cast<std::uint8_t>(xev[0] & 0x7Fu);
    const std::uint8_t keycode = xev[1];
    const std::uint32_t ev_time = conn.big_endian
                                      ? read_be<std::uint32_t>(xev.data() + 4)
                                      : read_le<std::uint32_t>(xev.data() + 4);
    const std::uint16_t raw_state = conn.big_endian
                                        ? read_be<std::uint16_t>(xev.data() + 28)
                                        : read_le<std::uint16_t>(xev.data() + 28);

    // Mask out NumLock, mouse buttons (0x1F00), and XKB layout group bits (0x6000)!
    const std::uint16_t numlock = x11_.numlock_mask();
    const std::uint16_t other_mods_mask = static_cast<std::uint16_t>(
        (kX11ControlMask | kX11Mod1Mask | kX11Mod3Mask | kX11Mod4Mask | kX11Mod5Mask) & ~numlock);

    const std::uint32_t keysym = x11_.keycode_to_keysym(keycode, raw_state);
    const bool is_shift_key = (keysym == kXK_Shift_L || keysym == kXK_Shift_R);

    // 1. Bare Shift Tap Detection (with X11 KeyRelease(t)+KeyPress(t) auto-repeat debounce)
    if (is_shift_key) {
        if (ev_type == kX11EventKeyPress) {
            if (ic.last_shift_release_keycode == keycode && ic.last_shift_release_time == ev_time && ev_time != 0) {
                // X11 hardware auto-repeat detected!
                ic.shift_autorepeated = true;
                ic.shift_tap_armed = false;
            } else if ((raw_state & other_mods_mask) == 0) {
                ic.shift_tap_armed = true;
                ic.shift_autorepeated = false;
                ic.shift_keycode = keycode;
                ic.shift_press_time = ev_time;
            } else {
                ic.shift_tap_armed = false;
            }
            forward_back_unconsumed();
            return;
        }
        if (ev_type == kX11EventKeyRelease) {
            ic.last_shift_release_keycode = keycode;
            ic.last_shift_release_time = ev_time;
            const bool valid_tap =
                ic.shift_tap_armed && !ic.shift_autorepeated && ic.shift_keycode == keycode &&
                (ev_time >= ic.shift_press_time) && ((ev_time - ic.shift_press_time) <= 250u);
            ic.shift_tap_armed = false;

            if (valid_tap) {
                const ProcessResult res = ic.session->process_key(KeyEvent::special(KeyCode::ShiftTap));
                if (!res.committed_text.empty()) {
                    send_xim_commit(conn, imid, icid, res.committed_text);
                }
                if ((popup_owner_comm_win_ == conn.server_comm_win && popup_owner_icid_ == icid) ||
                    ic.focused || !popup_mapped_) {
                    popup_owner_comm_win_ = conn.server_comm_win;
                    popup_owner_icid_ = icid;
                    update_popup_for_ic(ic);
                }
            }
            forward_back_unconsumed();
            return;
        }
    }

    if (ev_type == kX11EventKeyRelease) {
        forward_back_unconsumed();
        return;
    }
    if (ev_type != kX11EventKeyPress) {
        forward_back_unconsumed();
        return;
    }

    // Any non-Shift KeyPress cancels armed bare-Shift tap
    ic.shift_tap_armed = false;

    // Build platform-neutral KeyEvent
    std::uint8_t mods = kModNone;
    if ((raw_state & kX11ShiftMask) != 0) mods |= kModShift;
    if ((raw_state & kX11ControlMask) != 0) mods |= kModCtrl;
    if ((raw_state & (kX11Mod1Mask & ~numlock)) != 0) mods |= kModAlt;
    if ((raw_state & (kX11Mod4Mask & ~numlock)) != 0) mods |= kModSuper;

    // Bypass exotic Mod3/Mod5 combinations cleanly
    if ((raw_state & ((kX11Mod3Mask | kX11Mod5Mask) & ~numlock)) != 0) {
        ic.session->reset_composition();
        if (popup_owner_comm_win_ == conn.server_comm_win && popup_owner_icid_ == icid) {
            hide_popup();
        }
        forward_back_unconsumed();
        return;
    }

    KeyEvent kev{};
    kev.mods = mods;
    bool mapped = true;
    if (keysym >= 0x20u && keysym <= 0x7Eu) {
        kev.code = KeyCode::Char;
        kev.ch = static_cast<char>(keysym);
    } else if (keysym >= kXK_KP_0 && keysym <= kXK_KP_9) {
        kev.code = KeyCode::Char;
        kev.ch = static_cast<char>('0' + (keysym - kXK_KP_0));
    } else {
        switch (keysym) {
            case kXK_BackSpace: kev.code = KeyCode::Backspace; break;
            case kXK_Delete:
            case kXK_KP_Delete: kev.code = KeyCode::Delete; break;
            case kXK_Return:
            case kXK_KP_Enter: kev.code = KeyCode::Enter; break;
            case kXK_Escape: kev.code = KeyCode::Escape; break;
            case kXK_Tab:
            case kXK_KP_Tab: kev.code = KeyCode::Tab; break;
            case kXK_Up:
            case kXK_KP_Up: kev.code = KeyCode::Up; break;
            case kXK_Down:
            case kXK_KP_Down: kev.code = KeyCode::Down; break;
            case kXK_Left:
            case kXK_KP_Left: kev.code = KeyCode::Left; break;
            case kXK_Right:
            case kXK_KP_Right: kev.code = KeyCode::Right; break;
            case kXK_Page_Up:
            case kXK_KP_Prior: kev.code = KeyCode::PageUp; break;
            case kXK_Page_Down:
            case kXK_KP_Next: kev.code = KeyCode::PageDown; break;
            case kXK_Home:
            case kXK_KP_Home: kev.code = KeyCode::Home; break;
            case kXK_End:
            case kXK_KP_End: kev.code = KeyCode::End; break;
            case kXK_KP_Space: kev.code = KeyCode::Char; kev.ch = ' '; break;
            case kXK_KP_Multiply: kev.code = KeyCode::Char; kev.ch = '*'; break;
            case kXK_KP_Add: kev.code = KeyCode::Char; kev.ch = '+'; break;
            case kXK_KP_Separator: kev.code = KeyCode::Char; kev.ch = ','; break;
            case kXK_KP_Subtract: kev.code = KeyCode::Char; kev.ch = '-'; break;
            case kXK_KP_Decimal: kev.code = KeyCode::Char; kev.ch = '.'; break;
            case kXK_KP_Divide: kev.code = KeyCode::Char; kev.ch = '/'; break;
            case kXK_KP_Equal: kev.code = KeyCode::Char; kev.ch = '='; break;
            default: mapped = false; break;
        }
    }

    if (!mapped) {
        forward_back_unconsumed();
        return;
    }

    const ProcessResult res = ic.session->process_key(kev);
    popup_owner_comm_win_ = conn.server_comm_win;
    popup_owner_icid_ = icid;
    update_popup_for_ic(ic);

    if (!res.handled) {
        forward_back_unconsumed();
        return;
    }

    if (!res.committed_text.empty()) {
        send_xim_commit(conn, imid, icid, res.committed_text);
    }
    if (need_sync_reply) {
        send_xim_sync_reply(conn, imid, icid);
    }
}

void XimServer::update_popup_for_ic(const InputContextState& ic) {
    const PreeditView view = ic.session->current_preedit_view();
    if (!view.visible) {
        hide_popup();
        return;
    }

    last_frame_ = renderer_.render(view, config_.dark_theme);
    if (last_frame_.width <= 0 || last_frame_.height <= 0) {
        hide_popup();
        return;
    }

    // Resolve cursor SpotLocation relative to XNFocusWindow (fallback XNClientWindow) into root coords
    const std::uint32_t anchor_win = (ic.focus_win != 0) ? ic.focus_win : ic.client_win;
    int root_spot_x = 120;
    int root_spot_y = 120;
    int line_h = ic.line_space;

    if (anchor_win != 0) {
        if (ic.has_spot) {
            if (const auto tr = x11_.translate_coordinates(anchor_win, x11_.root_window(),
                                                           ic.spot_x, ic.spot_y);
                tr.has_value()) {
                root_spot_x = tr->first;
                root_spot_y = tr->second;
                // Note: XNSpotLocation y is typically the text baseline, so offset slightly downward
                line_h = 6;
            }
        } else {
            // Fallback for XIMPreeditNothing (0x0408) clients: bottom-left of focus/client window
            const auto geom = x11_.get_geometry(anchor_win);
            const auto tr = x11_.translate_coordinates(anchor_win, x11_.root_window(),
                                                       8, geom.has_value() ? std::max(0, geom->height - 28) : 24);
            if (tr.has_value()) {
                root_spot_x = tr->first;
                root_spot_y = tr->second;
                line_h = 20;
            }
        }
    }

    const PopupGeometry pg = CandidateRenderer::compute_popup_geometry(
        root_spot_x, root_spot_y, line_h,
        last_frame_.width, last_frame_.height,
        x11_.screen_width(), x11_.screen_height());

    (void)x11_.configure_window_above(popup_win_, pg.x, pg.y, pg.width, pg.height);
    if (!popup_mapped_) {
        (void)x11_.map_window(popup_win_);
        popup_mapped_ = true;
    }
    redraw_popup();
}

void XimServer::redraw_popup() {
    if (!popup_mapped_ || last_frame_.width <= 0 || last_frame_.height <= 0) return;
    const auto zpix = last_frame_.pack_zpixmap(x11_.pixel_format());
    (void)x11_.put_image_zpixmap(popup_win_, popup_gc_,
                                 last_frame_.width, last_frame_.height,
                                 0, 0, zpix);
}

void XimServer::hide_popup() {
    if (popup_mapped_ && popup_win_ != 0 && x11_.is_connected()) {
        (void)x11_.unmap_window(popup_win_);
    }
    popup_mapped_ = false;
    popup_owner_comm_win_ = 0;
    popup_owner_icid_ = 0;
}

} // namespace flypy
