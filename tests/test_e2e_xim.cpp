#include "test_framework.hpp"
#include "core/platform_nosudo.hpp"
#include "embedded_resources.hpp"
#include "frontend/xim/x11_wire.hpp"
#include "frontend/xim/xim_protocol.hpp"
#include "frontend/xim/xim_server.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <clocale>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fcntl.h>
#include <fstream>
#include <map>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <string>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>
#include <unordered_map>
#include <vector>

#ifdef FLYPY_HAS_HOST_LIBX11
#include <X11/XKBlib.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/keysym.h>
#endif

using namespace flypy;

namespace {

// ============================================================================
// Self-contained Multi-Client X11 Core Wire Broker (Zero Xvfb/Wayland needed!)
// Supports both raw protocol tests AND live /usr/lib64/libX11.so.6 XOpenIM!
// ============================================================================
class MiniX11Broker {
public:
    static constexpr std::uint32_t kRootWin = 0x00000101u;
    static constexpr std::uint32_t kRootVisual = 0x00000021u;

    MiniX11Broker() {
        // Seed standard predefined X11 atoms (1..68)
        intern("PRIMARY");             // 1
        intern("SECONDARY");           // 2
        intern("ARC");                 // 3
        intern("ATOM");                // 4 = XA_ATOM
        while (next_atom_ < 31) {
            intern("_PREDEF_" + std::to_string(next_atom_));
        }
        intern("STRING");              // 31 = XA_STRING
        intern("VISUALID");            // 32
        intern("WINDOW");              // 33 = XA_WINDOW

        WinInfo root{};
        root.id = kRootWin;
        root.owner_client = -1;
        root.x = 0;
        root.y = 0;
        root.w = 1920;
        root.h = 1080;
        root.mapped = true;
        windows_[kRootWin] = root;
    }

    ~MiniX11Broker() {
        stop();
    }

    int start_listening() {
        listen_fd_ = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (listen_fd_ < 0) return -1;
        int one = 1;
        (void)::setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

        // Bind an ephemeral display number in 140..240 (TCP port 6140..6240)
        for (int disp = 140; disp < 260; ++disp) {
            struct sockaddr_in sin{};
            sin.sin_family = AF_INET;
            sin.sin_port = htons(static_cast<std::uint16_t>(6000 + disp));
            sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            if (::bind(listen_fd_, reinterpret_cast<const struct sockaddr*>(&sin), sizeof(sin)) == 0 &&
                ::listen(listen_fd_, 16) == 0) {
                (void)::fcntl(listen_fd_, F_SETFL, O_NONBLOCK);
                display_num_ = disp;
                return disp;
            }
        }
        ::close(listen_fd_);
        listen_fd_ = -1;
        return -1;
    }

    void stop() {
        for (auto& [fd, _c] : clients_) {
            ::close(fd);
        }
        clients_.clear();
        if (listen_fd_ >= 0) {
            ::close(listen_fd_);
            listen_fd_ = -1;
        }
    }

    [[nodiscard]] int listen_fd() const noexcept { return listen_fd_; }
    [[nodiscard]] int display_num() const noexcept { return display_num_; }

    std::uint32_t intern(const std::string& name) {
        if (auto it = atom_by_name_.find(name); it != atom_by_name_.end()) {
            return it->second;
        }
        const std::uint32_t id = next_atom_++;
        atom_by_name_[name] = id;
        name_by_atom_[id] = name;
        return id;
    }

    void set_root_xim_servers(const std::vector<std::uint32_t>& atoms) {
        PropVal pv;
        pv.type = kXaAtom;
        pv.format = 32;
        pv.data.resize(atoms.size() * 4);
        for (std::size_t i = 0; i < atoms.size(); ++i) {
            write_le<std::uint32_t>(pv.data.data() + i * 4, atoms[i]);
        }
        windows_[kRootWin].props[intern("XIM_SERVERS")] = std::move(pv);
    }

    [[nodiscard]] std::vector<std::uint32_t> get_root_xim_servers() {
        std::vector<std::uint32_t> out;
        const auto& props = windows_[kRootWin].props;
        auto it = props.find(intern("XIM_SERVERS"));
        if (it != props.end() && it->second.format == 32) {
            for (std::size_t i = 0; i + 4 <= it->second.data.size(); i += 4) {
                out.push_back(read_le<std::uint32_t>(it->second.data.data() + i));
            }
        }
        return out;
    }

    [[nodiscard]] std::size_t put_image_calls() const noexcept { return put_image_count_; }

    void step(int poll_timeout_ms = 0) {
        if (listen_fd_ < 0) return;
        std::vector<struct pollfd> pfds;
        pfds.push_back({.fd = listen_fd_, .events = POLLIN, .revents = 0});
        for (auto& [fd, cl] : clients_) {
            short ev = POLLIN;
            if (!cl.out_buf.empty()) ev |= POLLOUT;
            pfds.push_back({.fd = fd, .events = ev, .revents = 0});
        }

        if (::poll(pfds.data(), pfds.size(), poll_timeout_ms) <= 0) return;

        if ((pfds[0].revents & POLLIN) != 0) {
            while (true) {
                const int cfd = ::accept(listen_fd_, nullptr, nullptr);
                if (cfd < 0) break;
                (void)::fcntl(cfd, F_SETFL, O_NONBLOCK);
                int one = 1;
                (void)::setsockopt(cfd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
                ClientState cs;
                cs.fd = cfd;
                cs.client_idx = next_client_idx_++;
                clients_.emplace(cfd, std::move(cs));
            }
        }

        std::vector<int> dead_fds;
        for (std::size_t i = 1; i < pfds.size(); ++i) {
            const int fd = pfds[i].fd;
            auto it = clients_.find(fd);
            if (it == clients_.end()) continue;
            ClientState& cl = it->second;

            if ((pfds[i].revents & POLLOUT) != 0 && !cl.out_buf.empty()) {
                const ssize_t nw = ::send(fd, cl.out_buf.data(), cl.out_buf.size(), MSG_NOSIGNAL);
                if (nw > 0) {
                    cl.out_buf.erase(cl.out_buf.begin(), cl.out_buf.begin() + nw);
                } else if (nw < 0 && errno != EINTR && errno != EAGAIN) {
                    dead_fds.push_back(fd);
                    continue;
                }
            }

            if ((pfds[i].revents & (POLLIN | POLLHUP | POLLERR)) != 0) {
                std::uint8_t tmp[8192];
                const ssize_t nr = ::recv(fd, tmp, sizeof(tmp), 0);
                if (nr > 0) {
                    cl.in_buf.insert(cl.in_buf.end(), tmp, tmp + nr);
                    process_client_buffer(cl);
                    // Immediately attempt opportunistic flush for ultra-low latency
                    if (!cl.out_buf.empty()) {
                        const ssize_t nw = ::send(fd, cl.out_buf.data(), cl.out_buf.size(), MSG_NOSIGNAL);
                        if (nw > 0) {
                            cl.out_buf.erase(cl.out_buf.begin(), cl.out_buf.begin() + nw);
                        }
                    }
                } else if (nr == 0 || (nr < 0 && errno != EINTR && errno != EAGAIN)) {
                    dead_fds.push_back(fd);
                }
            }
        }

        for (int dfd : dead_fds) {
            cleanup_disconnected_client(dfd);
        }
    }

private:
    struct PropVal {
        std::uint32_t type = 0;
        std::uint8_t format = 8;
        std::vector<std::uint8_t> data;
    };

    struct WinInfo {
        std::uint32_t id = 0;
        std::uint32_t parent = kRootWin;
        int owner_client = -1;
        int x = 0, y = 0, w = 100, h = 100;
        bool mapped = false;
        std::unordered_map<std::uint32_t, PropVal> props;
        std::unordered_map<int, std::uint32_t> event_masks; // client_fd -> mask
    };

    struct ClientState {
        int fd = -1;
        std::uint32_t client_idx = 1;
        bool handshake_done = false;
        bool big_endian = false;
        std::uint16_t seq = 0;
        std::vector<std::uint8_t> in_buf;
        std::vector<std::uint8_t> out_buf;
    };

    static std::uint16_t rd16(const ClientState& c, const std::uint8_t* p) {
        return c.big_endian ? read_be<std::uint16_t>(p) : read_le<std::uint16_t>(p);
    }
    static std::int16_t rdi16(const ClientState& c, const std::uint8_t* p) {
        return static_cast<std::int16_t>(rd16(c, p));
    }
    static std::uint32_t rd32(const ClientState& c, const std::uint8_t* p) {
        return c.big_endian ? read_be<std::uint32_t>(p) : read_le<std::uint32_t>(p);
    }
    static void wr16(const ClientState& c, std::uint8_t* p, std::uint16_t v) {
        if (c.big_endian) write_be<std::uint16_t>(p, v);
        else write_le<std::uint16_t>(p, v);
    }
    static void wr32(const ClientState& c, std::uint8_t* p, std::uint32_t v) {
        if (c.big_endian) write_be<std::uint32_t>(p, v);
        else write_le<std::uint32_t>(p, v);
    }

    void cleanup_disconnected_client(int fd) {
        ::close(fd);
        clients_.erase(fd);
        std::vector<std::uint32_t> owned_wins;
        for (const auto& [wid, wi] : windows_) {
            if (wid != kRootWin && wi.owner_client == fd) {
                owned_wins.push_back(wid);
            }
        }
        for (std::uint32_t wid : owned_wins) {
            destroy_window_and_notify(wid);
        }
    }

    void destroy_window_and_notify(std::uint32_t wid) {
        auto it = windows_.find(wid);
        if (it == windows_.end() || wid == kRootWin) return;
        const auto masks = it->second.event_masks;
        const int owner_fd = it->second.owner_client;
        windows_.erase(it);

        for (auto sit = selection_owners_.begin(); sit != selection_owners_.end();) {
            if (sit->second == wid) sit = selection_owners_.erase(sit);
            else ++sit;
        }

        auto emit_destroy = [&](int target_fd) {
            auto cit = clients_.find(target_fd);
            if (cit == clients_.end()) return;
            std::array<std::uint8_t, 32> ev{};
            ev[0] = kX11EventDestroyNotify;
            wr16(cit->second, ev.data() + 2, cit->second.seq);
            wr32(cit->second, ev.data() + 4, wid);
            wr32(cit->second, ev.data() + 8, wid);
            cit->second.out_buf.insert(cit->second.out_buf.end(), ev.begin(), ev.end());
        };

        for (const auto& [cfd, mask] : masks) {
            if ((mask & kX11StructureNotifyMask) != 0) {
                emit_destroy(cfd);
            }
        }
        if (owner_fd >= 0 && masks.find(owner_fd) == masks.end()) {
            emit_destroy(owner_fd);
        }
    }

    void process_client_buffer(ClientState& cl) {
        if (!cl.handshake_done) {
            if (cl.in_buf.size() < 12) return;
            cl.big_endian = (cl.in_buf[0] == 0x42u); // 'B'
            const std::uint16_t nlen = rd16(cl, cl.in_buf.data() + 6);
            const std::uint16_t dlen = rd16(cl, cl.in_buf.data() + 8);
            const std::size_t pad_n = (4 - (nlen & 3u)) & 3u;
            const std::size_t pad_d = (4 - (dlen & 3u)) & 3u;
            const std::size_t setup_total = 12 + nlen + pad_n + dlen + pad_d;
            if (cl.in_buf.size() < setup_total) return;
            cl.in_buf.erase(cl.in_buf.begin(), cl.in_buf.begin() + static_cast<std::ptrdiff_t>(setup_total));
            cl.handshake_done = true;

            // Build exact ConnSetupSuccess (8B prefix + 32B hdr + 8B vendor + 8B FORMAT + 40B SCREEN + 8B DEPTH + 24B VISUAL = 128B)
            std::vector<std::uint8_t> rep(128, 0);
            rep[0] = 1; // Success
            wr16(cl, rep.data() + 2, 11);
            wr16(cl, rep.data() + 4, 0);
            wr16(cl, rep.data() + 6, (128 - 8) / 4); // 30 words

            std::uint8_t* b = rep.data() + 8;
            wr32(cl, b + 0, 11000000);
            wr32(cl, b + 4, cl.client_idx << 21); // Distinct resource_id_base per client!
            wr32(cl, b + 8, 0x001FFFFFu);         // resource_id_mask
            wr32(cl, b + 12, 256);
            wr16(cl, b + 16, 5);                  // vendor_len = 5 ("flypy" + 3B pad = 8B)
            wr16(cl, b + 18, 16384);              // max_request_length = 64KB
            b[20] = 1;                            // roots_len = 1 (CARD8)
            b[21] = 1;                            // formats_len = 1 (CARD8)
            b[22] = cl.big_endian ? 1 : 0;        // image_byte_order
            b[23] = cl.big_endian ? 1 : 0;        // bitmap_bit_order
            b[24] = 32;                           // scanline_unit
            b[25] = 32;                           // scanline_pad
            b[26] = 8;                            // min_keycode = 8
            b[27] = 135;                          // max_keycode = 135
            std::memcpy(b + 32, "flypy", 5);

            // FORMAT at b + 40 (8B)
            std::uint8_t* fmt = b + 40;
            fmt[0] = 24; // depth = 24
            fmt[1] = 32; // bpp = 32
            fmt[2] = 32; // scanline_pad = 32

            // SCREEN at b + 48 (40B)
            std::uint8_t* scr = b + 48;
            wr32(cl, scr + 0, kRootWin);
            wr32(cl, scr + 4, 0x20u);             // default_colormap
            wr32(cl, scr + 8, 0x00FFFFFFu);       // white_pixel
            wr32(cl, scr + 12, 0x00000000u);      // black_pixel
            wr32(cl, scr + 16, 0);
            wr16(cl, scr + 20, 1920);
            wr16(cl, scr + 22, 1080);
            wr16(cl, scr + 24, 508);
            wr16(cl, scr + 26, 285);
            wr16(cl, scr + 28, 1);
            wr16(cl, scr + 30, 1);
            wr32(cl, scr + 32, kRootVisual);      // root_visual (CARD32)
            scr[36] = 0;
            scr[37] = 0;
            scr[38] = 24;                         // root_depth = 24
            scr[39] = 1;                          // allowed_depths_len = 1

            // DEPTH at b + 88 (8B)
            std::uint8_t* dep = b + 88;
            dep[0] = 24;
            wr16(cl, dep + 2, 1);                 // visuals_len = 1

            // VISUALTYPE at b + 96 (24B)
            std::uint8_t* vis = b + 96;
            wr32(cl, vis + 0, kRootVisual);
            vis[4] = 4;                           // TrueColor = 4
            vis[5] = 8;                           // bits_per_rgb = 8
            wr16(cl, vis + 6, 256);
            wr32(cl, vis + 8, 0x00FF0000u);
            wr32(cl, vis + 12, 0x0000FF00u);
            wr32(cl, vis + 16, 0x000000FFu);

            cl.out_buf.insert(cl.out_buf.end(), rep.begin(), rep.end());
        }

        while (cl.in_buf.size() >= 4) {
            const std::uint8_t op = cl.in_buf[0];
            const std::uint8_t data1 = cl.in_buf[1];
            std::size_t req_words = rd16(cl, cl.in_buf.data() + 2);
            std::size_t hdr_off = 4;
            if (req_words == 0) {
                if (cl.in_buf.size() < 8) return;
                req_words = rd32(cl, cl.in_buf.data() + 4);
                hdr_off = 8;
            }
            const std::size_t req_bytes = req_words * 4u;
            if (req_bytes < hdr_off || cl.in_buf.size() < req_bytes) return;

            ++cl.seq;
            handle_x11_request(cl, op, data1, std::span<const std::uint8_t>(cl.in_buf.data(), req_bytes));
            cl.in_buf.erase(cl.in_buf.begin(), cl.in_buf.begin() + static_cast<std::ptrdiff_t>(req_bytes));
        }
    }

    void send_reply32(ClientState& cl, std::uint8_t data1,
                      std::span<const std::uint8_t, 24> fields24,
                      std::span<const std::uint8_t> extra = {}) {
        const std::size_t pad = (4 - (extra.size() & 3u)) & 3u;
        const std::size_t extra_total = extra.size() + pad;
        std::vector<std::uint8_t> rep(32 + extra_total, 0);
        rep[0] = 1; // Reply
        rep[1] = data1;
        wr16(cl, rep.data() + 2, cl.seq);
        wr32(cl, rep.data() + 4, static_cast<std::uint32_t>(extra_total / 4));
        std::memcpy(rep.data() + 8, fields24.data(), 24);
        if (!extra.empty()) {
            std::memcpy(rep.data() + 32, extra.data(), extra.size());
        }
        cl.out_buf.insert(cl.out_buf.end(), rep.begin(), rep.end());
    }

    void handle_x11_request(ClientState& cl, std::uint8_t op, std::uint8_t data1,
                            std::span<const std::uint8_t> req) {
        std::array<std::uint8_t, 24> f24{};

        switch (op) {
            case 1: { // CreateWindow
                if (req.size() < 32) break;
                WinInfo wi;
                wi.id = rd32(cl, req.data() + 4);
                wi.parent = rd32(cl, req.data() + 8);
                wi.owner_client = cl.fd;
                wi.x = rdi16(cl, req.data() + 12);
                wi.y = rdi16(cl, req.data() + 14);
                wi.w = rd16(cl, req.data() + 16);
                wi.h = rd16(cl, req.data() + 18);
                const std::uint32_t vmask = rd32(cl, req.data() + 28);
                std::size_t vo = 32;
                for (std::uint32_t bit = 0; bit < 16 && vo + 4 <= req.size(); ++bit) {
                    if ((vmask & (1u << bit)) != 0) {
                        if ((1u << bit) == 0x0800u) { // CWEventMask
                            wi.event_masks[cl.fd] = rd32(cl, req.data() + vo);
                        }
                        vo += 4;
                    }
                }
                windows_[wi.id] = std::move(wi);
                break;
            }
            case 2: { // ChangeWindowAttributes
                if (req.size() < 12) break;
                const std::uint32_t wid = rd32(cl, req.data() + 4);
                const std::uint32_t vmask = rd32(cl, req.data() + 8);
                if (auto it = windows_.find(wid); it != windows_.end()) {
                    std::size_t vo = 12;
                    for (std::uint32_t bit = 0; bit < 16 && vo + 4 <= req.size(); ++bit) {
                        if ((vmask & (1u << bit)) != 0) {
                            if ((1u << bit) == 0x0800u) {
                                it->second.event_masks[cl.fd] = rd32(cl, req.data() + vo);
                            }
                            vo += 4;
                        }
                    }
                }
                break;
            }
            case 3: { // GetWindowAttributes
                wr32(cl, f24.data() + 0, kRootVisual);
                wr16(cl, f24.data() + 4, 1); // InputOutput
                f24[18] = 2; // IsViewable
                send_reply32(cl, 0, f24);
                break;
            }
            case 4: { // DestroyWindow
                if (req.size() >= 8) {
                    destroy_window_and_notify(rd32(cl, req.data() + 4));
                }
                break;
            }
            case 8: { // MapWindow
                if (req.size() >= 8) {
                    const std::uint32_t wid = rd32(cl, req.data() + 4);
                    if (auto it = windows_.find(wid); it != windows_.end()) {
                        it->second.mapped = true;
                    }
                }
                break;
            }
            case 10: { // UnmapWindow
                if (req.size() >= 8) {
                    const std::uint32_t wid = rd32(cl, req.data() + 4);
                    if (auto it = windows_.find(wid); it != windows_.end()) {
                        it->second.mapped = false;
                    }
                }
                break;
            }
            case 12: { // ConfigureWindow
                if (req.size() < 12) break;
                const std::uint32_t wid = rd32(cl, req.data() + 4);
                const std::uint16_t mask = rd16(cl, req.data() + 8);
                if (auto it = windows_.find(wid); it != windows_.end()) {
                    std::size_t vo = 12;
                    if ((mask & 0x01u) && vo + 4 <= req.size()) { it->second.x = static_cast<int>(rd32(cl, req.data() + vo)); vo += 4; }
                    if ((mask & 0x02u) && vo + 4 <= req.size()) { it->second.y = static_cast<int>(rd32(cl, req.data() + vo)); vo += 4; }
                    if ((mask & 0x04u) && vo + 4 <= req.size()) { it->second.w = static_cast<int>(rd32(cl, req.data() + vo)); vo += 4; }
                    if ((mask & 0x08u) && vo + 4 <= req.size()) { it->second.h = static_cast<int>(rd32(cl, req.data() + vo)); vo += 4; }
                }
                break;
            }
            case 14: { // GetGeometry
                const std::uint32_t wid = rd32(cl, req.data() + 4);
                auto it = windows_.find(wid);
                if (it == windows_.end()) {
                    // Return X11 BadWindow (error code 3)
                    std::array<std::uint8_t, 32> err{};
                    err[0] = 0;
                    err[1] = 3; // BadWindow
                    wr16(cl, err.data() + 2, cl.seq);
                    wr32(cl, err.data() + 4, wid);
                    err[10] = 14;
                    cl.out_buf.insert(cl.out_buf.end(), err.begin(), err.end());
                    break;
                }
                wr32(cl, f24.data() + 0, kRootWin);
                wr16(cl, f24.data() + 4, static_cast<std::uint16_t>(it->second.x));
                wr16(cl, f24.data() + 6, static_cast<std::uint16_t>(it->second.y));
                wr16(cl, f24.data() + 8, static_cast<std::uint16_t>(it->second.w));
                wr16(cl, f24.data() + 10, static_cast<std::uint16_t>(it->second.h));
                send_reply32(cl, 24, f24);
                break;
            }
            case 16: { // InternAtom
                if (req.size() < 8) break;
                const std::uint16_t nlen = rd16(cl, req.data() + 4);
                std::string name;
                if (8u + static_cast<std::size_t>(nlen) <= req.size()) {
                    name.assign(reinterpret_cast<const char*>(req.data() + 8), nlen);
                }
                std::uint32_t atom = 0;
                if (data1 != 0) {
                    auto it = atom_by_name_.find(name);
                    if (it != atom_by_name_.end()) atom = it->second;
                } else {
                    atom = intern(name);
                }
                wr32(cl, f24.data() + 0, atom);
                send_reply32(cl, 0, f24);
                break;
            }
            case 17: { // GetAtomName (Required by real libX11.so.6 XOpenIM!)
                const std::uint32_t atom = rd32(cl, req.data() + 4);
                std::string name;
                if (auto it = name_by_atom_.find(atom); it != name_by_atom_.end()) {
                    name = it->second;
                }
                wr16(cl, f24.data() + 0, static_cast<std::uint16_t>(name.size()));
                send_reply32(cl, 0, f24,
                             std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(name.data()),
                                                           name.size()));
                break;
            }
            case 18: { // ChangeProperty
                if (req.size() < 24) break;
                const std::uint32_t wid = rd32(cl, req.data() + 4);
                const std::uint32_t prop = rd32(cl, req.data() + 8);
                const std::uint32_t type = rd32(cl, req.data() + 12);
                const std::uint8_t fmt = req[16];
                const std::uint32_t nelems = rd32(cl, req.data() + 20);
                const std::size_t elem_sz = (fmt == 32) ? 4 : ((fmt == 16) ? 2 : 1);
                const std::size_t nbytes = std::min<std::size_t>(req.size() - 24, nelems * elem_sz);

                auto& pv = windows_[wid].props[prop];
                pv.type = type;
                pv.format = fmt;
                const auto* src = req.data() + 24;
                if (data1 == kX11PropModeReplace) {
                    pv.data.assign(src, src + nbytes);
                } else if (data1 == kX11PropModeAppend) {
                    pv.data.insert(pv.data.end(), src, src + nbytes);
                } else if (data1 == kX11PropModePrepend) {
                    pv.data.insert(pv.data.begin(), src, src + nbytes);
                }
                break;
            }
            case 19: { // DeleteProperty
                if (req.size() >= 12) {
                    const std::uint32_t wid = rd32(cl, req.data() + 4);
                    const std::uint32_t prop = rd32(cl, req.data() + 8);
                    windows_[wid].props.erase(prop);
                }
                break;
            }
            case 20: { // GetProperty
                if (req.size() < 24) break;
                const std::uint32_t wid = rd32(cl, req.data() + 4);
                const std::uint32_t prop = rd32(cl, req.data() + 8);
                const std::uint32_t long_off = rd32(cl, req.data() + 16);
                const std::uint32_t long_len = rd32(cl, req.data() + 20);

                auto wit = windows_.find(wid);
                if (wit == windows_.end() || !wit->second.props.contains(prop)) {
                    send_reply32(cl, 0, f24);
                    break;
                }
                const PropVal pv = wit->second.props.at(prop);
                const std::size_t byte_off = std::min<std::size_t>(pv.data.size(), static_cast<std::size_t>(long_off) * 4u);
                const std::size_t max_bytes = static_cast<std::size_t>(long_len) * 4u;
                const std::size_t ret_bytes = std::min<std::size_t>(pv.data.size() - byte_off, max_bytes);
                const std::size_t after = pv.data.size() - byte_off - ret_bytes;

                const std::size_t elem_sz = (pv.format == 32) ? 4 : ((pv.format == 16) ? 2 : 1);
                wr32(cl, f24.data() + 0, pv.type);
                wr32(cl, f24.data() + 4, static_cast<std::uint32_t>(after));
                wr32(cl, f24.data() + 8, static_cast<std::uint32_t>(ret_bytes / elem_sz));
                send_reply32(cl, pv.format, f24,
                             std::span<const std::uint8_t>(pv.data.data() + byte_off, ret_bytes));

                if (data1 != 0 && after == 0) {
                    wit->second.props.erase(prop);
                }
                break;
            }
            case 22: { // SetSelectionOwner
                if (req.size() >= 12) {
                    const std::uint32_t owner = rd32(cl, req.data() + 4);
                    const std::uint32_t sel = rd32(cl, req.data() + 8);
                    if (owner == 0) selection_owners_.erase(sel);
                    else selection_owners_[sel] = owner;
                }
                break;
            }
            case 23: { // GetSelectionOwner
                const std::uint32_t sel = rd32(cl, req.data() + 4);
                std::uint32_t owner = 0;
                if (auto it = selection_owners_.find(sel); it != selection_owners_.end()) {
                    owner = it->second;
                }
                wr32(cl, f24.data() + 0, owner);
                send_reply32(cl, 0, f24);
                break;
            }
            case 24: { // ConvertSelection
                if (req.size() < 24) break;
                const std::uint32_t requestor = rd32(cl, req.data() + 4);
                const std::uint32_t selection = rd32(cl, req.data() + 8);
                const std::uint32_t target = rd32(cl, req.data() + 12);
                const std::uint32_t prop = rd32(cl, req.data() + 16);
                const std::uint32_t time = rd32(cl, req.data() + 20);

                auto sit = selection_owners_.find(selection);
                if (sit != selection_owners_.end() && windows_.contains(sit->second)) {
                    const std::uint32_t owner_win = sit->second;
                    const int owner_fd = windows_[owner_win].owner_client;
                    if (auto cit = clients_.find(owner_fd); cit != clients_.end()) {
                        std::array<std::uint8_t, 32> ev{};
                        ev[0] = kX11EventSelectionRequest;
                        wr16(cit->second, ev.data() + 2, cit->second.seq);
                        wr32(cit->second, ev.data() + 4, time);
                        wr32(cit->second, ev.data() + 8, owner_win);
                        wr32(cit->second, ev.data() + 12, requestor);
                        wr32(cit->second, ev.data() + 16, selection);
                        wr32(cit->second, ev.data() + 20, target);
                        wr32(cit->second, ev.data() + 24, prop);
                        cit->second.out_buf.insert(cit->second.out_buf.end(), ev.begin(), ev.end());
                        break;
                    }
                }
                // No owner -> reply SelectionNotify with property = None
                std::array<std::uint8_t, 32> ev{};
                ev[0] = kX11EventSelectionNotify;
                wr16(cl, ev.data() + 2, cl.seq);
                wr32(cl, ev.data() + 4, time);
                wr32(cl, ev.data() + 8, requestor);
                wr32(cl, ev.data() + 12, selection);
                wr32(cl, ev.data() + 16, target);
                wr32(cl, ev.data() + 20, 0);
                cl.out_buf.insert(cl.out_buf.end(), ev.begin(), ev.end());
                break;
            }
            case 25: { // SendEvent
                if (req.size() < 44) break;
                const std::uint32_t dest_win = rd32(cl, req.data() + 4);
                auto wit = windows_.find(dest_win);
                if (wit == windows_.end()) break;
                auto cit = clients_.find(wit->second.owner_client);
                if (cit == clients_.end()) break;

                std::array<std::uint8_t, 32> ev{};
                std::memcpy(ev.data(), req.data() + 12, 32);
                ev[0] |= 0x80u;
                wr16(cit->second, ev.data() + 2, cit->second.seq);
                cit->second.out_buf.insert(cit->second.out_buf.end(), ev.begin(), ev.end());
                break;
            }
            case 36: // GrabServer
            case 37: // UngrabServer
            case 53: // CreatePixmap
            case 54: // FreePixmap
            case 55: // CreateGC
            case 60: // FreeGC
                break;
            case 40: { // TranslateCoordinates
                if (req.size() < 16) break;
                const std::uint32_t src_w = rd32(cl, req.data() + 4);
                const std::uint32_t dst_w = rd32(cl, req.data() + 8);
                const int sx = rdi16(cl, req.data() + 12);
                const int sy = rdi16(cl, req.data() + 14);
                int ax = sx, ay = sy;
                if (auto it = windows_.find(src_w); it != windows_.end()) {
                    ax += it->second.x;
                    ay += it->second.y;
                }
                if (auto it = windows_.find(dst_w); it != windows_.end()) {
                    ax -= it->second.x;
                    ay -= it->second.y;
                }
                wr32(cl, f24.data() + 0, 0);
                wr16(cl, f24.data() + 4, static_cast<std::uint16_t>(static_cast<std::int16_t>(ax)));
                wr16(cl, f24.data() + 6, static_cast<std::uint16_t>(static_cast<std::int16_t>(ay)));
                send_reply32(cl, 1, f24);
                break;
            }
            case 43: { // GetInputFocus (used by libX11 XSync!)
                wr32(cl, f24.data() + 0, kRootWin);
                send_reply32(cl, 1, f24);
                break;
            }
            case 72: { // PutImage
                ++put_image_count_;
                break;
            }
            case 98: { // QueryExtension -> return present = 0 (cleanly disables BIG-REQUESTS / XKEYBOARD)
                send_reply32(cl, 0, f24);
                break;
            }
            case 101: { // GetKeyboardMapping
                const std::uint8_t first_kc = req[4];
                const std::uint8_t count = req[5];
                constexpr std::uint8_t kSymsPerKc = 2;
                std::vector<std::uint8_t> table(static_cast<std::size_t>(count) * kSymsPerKc * 4u, 0);
                for (std::uint8_t i = 0; i < count; ++i) {
                    const std::uint8_t kc = static_cast<std::uint8_t>(first_kc + i);
                    std::uint32_t s0 = 0, s1 = 0;
                    if (kc >= 10 && kc <= 35) {
                        s0 = static_cast<std::uint32_t>('a' + (kc - 10));
                        s1 = static_cast<std::uint32_t>('A' + (kc - 10));
                    } else if (kc >= 36 && kc <= 45) {
                        s0 = static_cast<std::uint32_t>('0' + (kc - 36));
                        s1 = s0;
                    } else if (kc == 46) { s0 = ' '; s1 = ' '; }
                    else if (kc == 47) { s0 = '\''; s1 = '"'; }
                    else if (kc == 48) { s0 = ','; s1 = '<'; }
                    else if (kc == 49) { s0 = '.'; s1 = '>'; }
                    else if (kc == 50) { s0 = 0xFFE1u; s1 = 0xFFE1u; } // Shift_L
                    else if (kc == 51) { s0 = 0xFF08u; s1 = 0xFF08u; } // BackSpace
                    else if (kc == 52) { s0 = 0xFF0Du; s1 = 0xFF0Du; } // Return
                    else if (kc == 53) { s0 = 0xFF1Bu; s1 = 0xFF1Bu; } // Escape
                    else if (kc == 54) { s0 = 0xFF7Fu; s1 = 0xFF7Fu; } // Num_Lock
                    else if (kc == 55) { s0 = '='; s1 = '+'; }
                    else if (kc == 56) { s0 = '['; s1 = '{'; }
                    else if (kc == 57) { s0 = ']'; s1 = '}'; }
                    else if (kc == 58) { s0 = '\\'; s1 = '|'; }
                    else if (kc == 59) { s0 = 0xFFE3u; s1 = 0xFFE3u; } // Control_L
                    else if (kc == 80) { s0 = 0xFF9Cu; s1 = 0xFFB1u; } // KP_End / KP_1
                    else if (kc == 81) { s0 = 0xFF99u; s1 = 0xFFB2u; } // KP_Down / KP_2
                    else if (kc == 82) { s0 = 0xFF9Fu; s1 = 0xFFAEu; } // KP_Delete / KP_Decimal

                    wr32(cl, table.data() + static_cast<std::size_t>(i * 2 + 0) * 4, s0);
                    wr32(cl, table.data() + static_cast<std::size_t>(i * 2 + 1) * 4, s1);
                }
                send_reply32(cl, kSymsPerKc, f24, table);
                break;
            }
            case 119: { // GetModifierMapping
                // 8 modifiers * 1 keycode each; slot 4 (Mod2Mask = 0x10) = keycode 54 (Num_Lock)
                std::array<std::uint8_t, 8> mods{50, 0, 0, 0, 54, 0, 0, 0};
                send_reply32(cl, 1, f24, mods);
                break;
            }
            default:
                break;
        }
    }

    int listen_fd_ = -1;
    int display_num_ = -1;
    std::uint32_t next_client_idx_ = 1;
    std::uint32_t next_atom_ = 1;
    std::size_t put_image_count_ = 0;

    std::unordered_map<std::string, std::uint32_t> atom_by_name_;
    std::unordered_map<std::uint32_t, std::string> name_by_atom_;
    std::unordered_map<std::uint32_t, WinInfo> windows_;
    std::unordered_map<std::uint32_t, std::uint32_t> selection_owners_;
    std::map<int, ClientState> clients_;
};

void write_be16(std::vector<std::uint8_t>& v, std::uint16_t x) {
    v.push_back(static_cast<std::uint8_t>((x >> 8) & 0xFFu));
    v.push_back(static_cast<std::uint8_t>(x & 0xFFu));
}

void append_xauth_record(std::vector<std::uint8_t>& buf,
                         std::uint16_t family,
                         std::string_view addr,
                         std::string_view disp_num,
                         std::string_view name,
                         std::span<const std::uint8_t> cookie) {
    write_be16(buf, family);
    write_be16(buf, static_cast<std::uint16_t>(addr.size()));
    buf.insert(buf.end(), addr.begin(), addr.end());
    write_be16(buf, static_cast<std::uint16_t>(disp_num.size()));
    buf.insert(buf.end(), disp_num.begin(), disp_num.end());
    write_be16(buf, static_cast<std::uint16_t>(name.size()));
    buf.insert(buf.end(), name.begin(), name.end());
    write_be16(buf, static_cast<std::uint16_t>(cookie.size()));
    buf.insert(buf.end(), cookie.begin(), cookie.end());
}

} // namespace

FLYPY_TEST(E2EXim, SshForwardingXauthorityAndDisplayParser) {
    const std::string xa_path = "/tmp/flypy_xauth_test_" + std::to_string(static_cast<long>(::getpid()));
    std::vector<std::uint8_t> xa_bytes;
    const std::array<std::uint8_t, 16> cookie10{1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};

    // Simulate OpenSSH `ssh -X`: sshd writes FamilyLocal (256) + nodename + "10" (stripped of ".0")!
    append_xauth_record(xa_bytes, 256, "centos7-node", "10", "MIT-MAGIC-COOKIE-1", cookie10);
    {
        std::ofstream ofs(xa_path, std::ios::binary | std::ios::trunc);
        ofs.write(reinterpret_cast<const char*>(xa_bytes.data()), static_cast<std::streamsize>(xa_bytes.size()));
    }

    const auto p_ssh = parse_x11_display("localhost:10.0");
    ASSERT_TRUE(p_ssh.has_value());
    EXPECT_FALSE(p_ssh->use_unix_socket);
    EXPECT_TRUE(p_ssh->is_loopback);
    EXPECT_EQ(p_ssh->display_num, 10);

    const auto c_found = find_xauthority_cookie(*p_ssh, xa_path, "centos7-node");
    ASSERT_TRUE(c_found.has_value());
    EXPECT_EQ(c_found->name, "MIT-MAGIC-COOKIE-1");
    EXPECT_EQ(c_found->data.size(), 16u);
    EXPECT_EQ(c_found->data[0], 1u);
    EXPECT_EQ(c_found->data[15], 16u);

    // Non-matching display number must NOT return display 10's cookie
    const auto p_other = parse_x11_display("localhost:11.0");
    ASSERT_TRUE(p_other.has_value());
    EXPECT_FALSE(find_xauthority_cookie(*p_other, xa_path, "centos7-node").has_value());

    // Additional $DISPLAY formats (:0, unix:2.1, [::1]:3.0, invalid) & FamilyInternet / truncated Xauthority
    const auto p_local = parse_x11_display(":0");
    ASSERT_TRUE(p_local.has_value());
    EXPECT_TRUE(p_local->use_unix_socket);
    EXPECT_EQ(p_local->display_num, 0);

    const auto p_unix = parse_x11_display("unix:2.1");
    ASSERT_TRUE(p_unix.has_value());
    EXPECT_TRUE(p_unix->use_unix_socket);
    EXPECT_EQ(p_unix->display_num, 2);
    EXPECT_EQ(p_unix->screen_num, 1);

    const auto p_v6 = parse_x11_display("[::1]:3.0");
    ASSERT_TRUE(p_v6.has_value());
    EXPECT_FALSE(p_v6->use_unix_socket);
    EXPECT_TRUE(p_v6->is_loopback);
    EXPECT_EQ(p_v6->display_num, 3);

    EXPECT_FALSE(parse_x11_display("invalid_no_colon").has_value());
    EXPECT_FALSE(parse_x11_display(":abc").has_value());

    // FamilyInternet (0) 4-byte IPv4 record + truncated trailing garbage resilience
    std::vector<std::uint8_t> xa2;
    const std::array<std::uint8_t, 4> ip4{192, 168, 1, 50};
    append_xauth_record(xa2, 0, std::string_view(reinterpret_cast<const char*>(ip4.data()), 4),
                        "5", "MIT-MAGIC-COOKIE-1", cookie10);
    xa2.push_back(0x01); // Truncated trailing record -> must stop cleanly without OOB!
    {
        std::ofstream ofs(xa_path, std::ios::binary | std::ios::trunc);
        ofs.write(reinterpret_cast<const char*>(xa2.data()), static_cast<std::streamsize>(xa2.size()));
    }
    const auto p_tcp = parse_x11_display("192.168.1.50:5.0");
    ASSERT_TRUE(p_tcp.has_value());
    EXPECT_TRUE(find_xauthority_cookie(*p_tcp, xa_path, "centos7-node").has_value());

    ::unlink(xa_path.c_str());
}

FLYPY_TEST(E2EXim, IbusCoexistenceBigEndianClientNumLockCapsLockAndShiftDebounce) {
    ::setenv("XAUTHORITY", "", 1);

    MiniX11Broker broker;
    const int disp = broker.start_listening();
    ASSERT_GT(disp, 0);
    const std::string disp_str = "127.0.0.1:" + std::to_string(disp) + ".0";

    // Pre-populate `@server=ibus` on root window (CentOS 7 GNOME default!)
    const std::uint32_t atom_ibus = broker.intern("@server=ibus");
    const std::uint32_t atom_flypy = broker.intern("@server=flypy");
    broker.set_root_xim_servers({atom_ibus});

    SystemDictionary sys_dict;
    ASSERT_TRUE(sys_dict.load_from_memory(embedded::system_dictionary_bytes(), false).has_value());
    UserDictionary user_dict;
    FontEngine font;
    ASSERT_TRUE(font.load_embedded_fallback(embedded::fallback_font_16_bytes()));

    // Start XimServer in a child process OR pump inline — wait: `start()` does sync requests against broker!
    // Forking the broker into a helper child makes synchronous X11 requests 100% natural with zero threads!
    int ctrl_pipe[2]{-1, -1};
    ASSERT_EQ(::pipe(ctrl_pipe), 0);

    // Actually, let's run `XimServer` in a forked child while `broker` runs right here in the parent!
    // Wait: if `broker` runs in a forked child, BOTH `XimServer` AND any test client in the parent can
    // perform normal synchronous X11 calls simultaneously!
    ::close(ctrl_pipe[0]);
    ::close(ctrl_pipe[1]);

    int stats_pipe[2]{-1, -1};
    ASSERT_EQ(::pipe(stats_pipe), 0);

    const pid_t broker_pid = ::fork();
    ASSERT_GE(broker_pid, 0);
    if (broker_pid == 0) {
        ::close(stats_pipe[0]);
        const std::int64_t end_t = monotonic_ms() + 8000;
        while (monotonic_ms() < end_t) {
            broker.step(10);
        }
        ::close(stats_pipe[1]);
        _exit(0);
    }
    ::close(stats_pipe[1]);

    XimServer server(sys_dict, user_dict, font, ImeConfig{}, "flypy");
    auto sres = server.start(disp_str);
    ASSERT_TRUE(sres.has_value());

    // Connect an independent raw X11 client to inspect root properties & test BIG-ENDIAN ('B' = 0x42) XIM!
    X11WireClient cli;
    ASSERT_TRUE(cli.connect_display(disp_str).has_value());

    const std::uint32_t c_xim_servers = cli.intern_atom("XIM_SERVERS");
    const std::uint32_t c_ibus = cli.intern_atom("@server=ibus");
    const std::uint32_t c_flypy = cli.intern_atom("@server=flypy");
    const std::uint32_t c_xconnect = cli.intern_atom("_XIM_XCONNECT");
    const std::uint32_t c_xproto = cli.intern_atom("_XIM_PROTOCOL");
    (void)atom_ibus;
    (void)atom_flypy;

    // 1. Verify @server=ibus was preserved AND @server=flypy was appended!
    {
        const auto prop = cli.get_property(cli.root_window(), c_xim_servers, kXaAtom, 0, 32, false);
        ASSERT_TRUE(prop.has_value());
        ASSERT_EQ(prop->data.size(), 8u);
        EXPECT_EQ(read_le<std::uint32_t>(prop->data.data() + 0), c_ibus);
        EXPECT_EQ(read_le<std::uint32_t>(prop->data.data() + 4), c_flypy);
    }

    // 2. Perform _XIM_XCONNECT + BIG-ENDIAN ('B' = 0x42) XIM_CONNECT -> XIM_OPEN -> XIM_CREATE_IC -> KeyPress!
    const std::uint32_t cli_comm = cli.create_popup_window(0, 0, 1, 1, true, 0);
    const std::uint32_t focus_win = cli.create_popup_window(300, 400, 500, 300, false, 0);

    {
        std::array<std::uint8_t, 32> xconn{};
        xconn[0] = kX11EventClientMessage;
        xconn[1] = 32;
        write_le<std::uint32_t>(xconn.data() + 4, server.server_window());
        write_le<std::uint32_t>(xconn.data() + 8, c_xconnect);
        write_le<std::uint32_t>(xconn.data() + 12, cli_comm);
        (void)cli.send_event(server.server_window(), false, 0, xconn);
    }

    auto pump_both = [&](int loops = 15) {
        for (int i = 0; i < loops; ++i) {
            server.pump_events();
            ::usleep(1500);
        }
    };
    pump_both();

    std::uint32_t srv_comm = 0;
    std::array<std::uint8_t, 32> ev{};
    while (cli.poll_next_event(ev)) {
        if ((ev[0] & 0x7Fu) == kX11EventClientMessage &&
            read_le<std::uint32_t>(ev.data() + 8) == c_xconnect) {
            srv_comm = read_le<std::uint32_t>(ev.data() + 12);
        }
    }
    ASSERT_NE(srv_comm, 0u);

    auto send_be_xim = [&](const std::vector<std::uint8_t>& pkt) {
        if (pkt.size() <= 20) {
            std::array<std::uint8_t, 32> cm{};
            cm[0] = kX11EventClientMessage;
            cm[1] = 8;
            write_le<std::uint32_t>(cm.data() + 4, srv_comm);
            write_le<std::uint32_t>(cm.data() + 8, c_xproto);
            std::memcpy(cm.data() + 12, pkt.data(), pkt.size());
            (void)cli.send_event(srv_comm, false, 0, cm);
        } else {
            const std::uint32_t pa = cli.intern_atom("_CLI_C2S_PROP");
            (void)cli.change_property(srv_comm, pa, kXaString, 8, kX11PropModeAppend,
                                      pkt, static_cast<std::uint32_t>(pkt.size()));
            std::array<std::uint8_t, 32> cm{};
            cm[0] = kX11EventClientMessage;
            cm[1] = 32;
            write_le<std::uint32_t>(cm.data() + 4, srv_comm);
            write_le<std::uint32_t>(cm.data() + 8, c_xproto);
            write_le<std::uint32_t>(cm.data() + 12, static_cast<std::uint32_t>(pkt.size()));
            write_le<std::uint32_t>(cm.data() + 16, pa);
            (void)cli.send_event(srv_comm, false, 0, cm);
        }
    };

    auto recv_be_xim_packets = [&]() -> std::vector<std::vector<std::uint8_t>> {
        std::vector<std::vector<std::uint8_t>> out;
        while (cli.poll_next_event(ev)) {
            if ((ev[0] & 0x7Fu) != kX11EventClientMessage) continue;
            if (read_le<std::uint32_t>(ev.data() + 8) != c_xproto) continue;
            if (ev[1] == 8) {
                const std::uint16_t words = read_be<std::uint16_t>(ev.data() + 14);
                const std::size_t plen = 4 + static_cast<std::size_t>(words) * 4u;
                if (plen <= 20) {
                    out.emplace_back(ev.data() + 12, ev.data() + 12 + plen);
                }
            } else if (ev[1] == 32) {
                const std::uint32_t blen = read_le<std::uint32_t>(ev.data() + 12);
                const std::uint32_t patom = read_le<std::uint32_t>(ev.data() + 16);
                const auto p = cli.get_property(cli_comm, patom, 0, 0, (blen + 3) / 4 + 4, true);
                if (p.has_value() && !p->data.empty()) {
                    out.push_back(p->data);
                }
            }
        }
        return out;
    };

    // XIM_CONNECT in BIG-ENDIAN ('B' = 0x42)
    {
        xim::XimWriter w(/*big_endian=*/true);
        w.put_u8(0x42u); // 'B'
        w.put_u8(0);
        w.put_u16(1);
        w.put_u16(0);
        w.put_u16(0);
        send_be_xim(w.finalize_packet(xim::kXimConnect));
    }
    // XIM_OPEN ("zh_CN.UTF-8")
    {
        xim::XimWriter w(true);
        constexpr std::string_view kLoc = "zh_CN.UTF-8";
        w.put_u8(static_cast<std::uint8_t>(kLoc.size()));
        w.put_bytes(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(kLoc.data()), kLoc.size()));
        w.pad_to_4();
        send_be_xim(w.finalize_packet(xim::kXimOpen));
    }
    // XIM_CREATE_IC (with XNFocusWindow & nested XNSpotLocation, > 20B to test PropModeAppend!)
    {
        xim::XimWriter nest(true);
        nest.put_u16(xim::kIcAttrSpotLocation);
        nest.put_u16(4);
        nest.put_i16(50);
        nest.put_i16(60);

        xim::XimWriter attrs(true);
        attrs.put_u16(xim::kIcAttrInputStyle);
        attrs.put_u16(4);
        attrs.put_u32(xim::kXIMPreeditPosition | xim::kXIMStatusNothing);
        attrs.put_u16(xim::kIcAttrFocusWindow);
        attrs.put_u16(4);
        attrs.put_u32(focus_win);
        attrs.put_u16(xim::kIcAttrPreeditAttributes);
        attrs.put_u16(static_cast<std::uint16_t>(nest.body().size()));
        attrs.put_bytes(nest.body());

        xim::XimWriter w(true);
        w.put_u16(1); // imid = 1
        w.put_u16(static_cast<std::uint16_t>(attrs.body().size()));
        w.put_bytes(attrs.body());
        send_be_xim(w.finalize_packet(xim::kXimCreateIc));
    }
    pump_both(25);

    const auto init_pkts = recv_be_xim_packets();
    bool got_open_reply = false;
    bool got_create_ic_reply = false;
    bool got_set_event_mask = false;
    for (const auto& p : init_pkts) {
        if (p[0] == xim::kXimOpenReply) got_open_reply = true;
        if (p[0] == xim::kXimCreateIcReply) got_create_ic_reply = true;
        if (p[0] == xim::kXimSetEventMask) got_set_event_mask = true;
    }
    EXPECT_TRUE(got_open_reply);
    EXPECT_TRUE(got_create_ic_reply);
    EXPECT_TRUE(got_set_event_mask);

    // Send KeyPress events for "xn" + Space with NumLock (Mod2Mask = 0x10) ON!
    auto send_be_key = [&](std::uint8_t ev_type, std::uint8_t keycode, std::uint16_t state, std::uint32_t time_ms) {
        std::array<std::uint8_t, 32> xev{};
        xev[0] = ev_type;
        xev[1] = keycode;
        write_be<std::uint32_t>(xev.data() + 4, time_ms);
        write_be<std::uint32_t>(xev.data() + 12, focus_win);
        write_be<std::uint16_t>(xev.data() + 28, state);

        xim::XimWriter w(true);
        w.put_u16(1); // imid
        w.put_u16(1); // icid
        w.put_u16(xim::kXimSynchronous);
        w.put_u16(1);
        w.put_bytes(xev);
        send_be_xim(w.finalize_packet(xim::kXimForwardEvent));
    };

    // 'x' = keycode (10 + 'x'-'a' = 33), 'n' = (10 + 'n'-'a' = 23), ' ' = 46
    send_be_key(kX11EventKeyPress, 33, kX11Mod2Mask, 1000); // 'x' with NumLock ON
    send_be_key(kX11EventKeyPress, 23, kX11Mod2Mask, 1020); // 'n' with NumLock ON
    pump_both(20);
    EXPECT_TRUE(server.is_popup_mapped()); // Candidate popup mapped!

    // Test UNSET_IC_FOCUS hides popup cleanly
    {
        xim::XimWriter w(true);
        w.put_u16(1);
        w.put_u16(1);
        send_be_xim(w.finalize_packet(xim::kXimUnsetIcFocus));
    }
    pump_both(10);
    EXPECT_FALSE(server.is_popup_mapped());

    // Re-focus & press Space (46) -> must commit "小" and send XIM_SYNC_REPLY!
    {
        xim::XimWriter w(true);
        w.put_u16(1);
        w.put_u16(1);
        send_be_xim(w.finalize_packet(xim::kXimSetIcFocus));
    }
    send_be_key(kX11EventKeyPress, 46, kX11Mod2Mask, 1060);
    pump_both(20);

    bool got_commit = false;
    bool got_sync_reply = false;
    for (const auto& p : recv_be_xim_packets()) {
        if (p[0] == xim::kXimCommit) got_commit = true;
        if (p[0] == xim::kXimSyncReply) got_sync_reply = true;
    }
    EXPECT_TRUE(got_commit);
    EXPECT_TRUE(got_sync_reply);

    // Test Shift Hold (> 300ms: 2000 -> 2400ms) does NOT toggle to English, whereas < 250ms Tap DOES!
    send_be_key(kX11EventKeyPress, 50, 0, 2000);
    send_be_key(kX11EventKeyRelease, 50, kX11ShiftMask, 2400); // Held 400ms -> ignored!
    send_be_key(kX11EventKeyPress, 33, 0, 2450);               // 'x' -> still Chinese composing!
    pump_both(15);
    EXPECT_TRUE(server.is_popup_mapped());

    // Test XIM_RESET_IC (64 -> 65) clears composition & hides popup
    {
        xim::XimWriter w(true);
        w.put_u16(1);
        w.put_u16(1);
        send_be_xim(w.finalize_packet(xim::kXimResetIc));
    }
    pump_both(15);
    EXPECT_FALSE(server.is_popup_mapped());
    bool got_reset_reply = false;
    for (const auto& p : recv_be_xim_packets()) {
        if (p[0] == xim::kXimResetIcReply) got_reset_reply = true;
    }
    EXPECT_TRUE(got_reset_reply);

    // Test < 250ms bare Shift tap (3000 -> 3100ms) -> switches to DirectEnglish so 'x' bounces back!
    send_be_key(kX11EventKeyPress, 50, 0, 3000);
    send_be_key(kX11EventKeyRelease, 50, kX11ShiftMask, 3100);
    send_be_key(kX11EventKeyPress, 33, 0, 3150);
    pump_both(15);
    EXPECT_FALSE(server.is_popup_mapped());

    // Shutdown XimServer and verify `@server=ibus` is cleanly restored on root window!
    server.shutdown();
    pump_both(5);
    {
        const auto prop = cli.get_property(cli.root_window(), c_xim_servers, kXaAtom, 0, 32, false);
        ASSERT_TRUE(prop.has_value());
        ASSERT_EQ(prop->data.size(), 4u);
        EXPECT_EQ(read_le<std::uint32_t>(prop->data.data()), c_ibus);
    }

    cli.disconnect();
    ::kill(broker_pid, SIGTERM);
    (void)::waitpid(broker_pid, nullptr, 0);
    ::close(stats_pipe[0]);
}

FLYPY_TEST(E2EXim, SequenceWrapNumpadCapsLockCtrlBackslashMultiIcAndHandshake) {
    // Runs in BOTH ASan and `-static` builds (zero host libX11 dependency)!
    // Covers:
    //   - Full XIM discovery & handshake opcodes (SelectionRequest LOCALES/TRANSPORT with property=None,
    //     XIM_QUERY_EXTENSION, XIM_ENCODING_NEGOTIATION, XIM_GET_IM_VALUES, XIM_GET_IC_VALUES, XIM_SET_IC_VALUES)
    //   - H7: 65,540+ X11 requests crossing 16-bit sequence wrap-around (0xFFFF -> 0x0000 -> 0x0001)
    //   - M8: Numpad candidate selection (`XK_KP_1`) & smart decimal (`XK_KP_1` + `XK_KP_Decimal` -> "1.")
    //   - M9: Unfocused IC trailing KeyRelease does NOT hijack popup ownership; DestroyNotify unmaps popup
    //   - M10: `Ctrl+\` toggles Chinese/English mode without leaking SIGQUIT
    //   - M12: Root `ConfigureNotify` updates screen bounds; `Expose` triggers `PutImage` redraw
    //   - `CapsLock` (`kX11LockMask`), `<250ms` `Shift+letter` chord, and X11 auto-repeat debounce
    const char* prev_xa = std::getenv("XAUTHORITY");
    const std::string saved_xa = (prev_xa != nullptr) ? prev_xa : "";
    const bool had_xa = (prev_xa != nullptr);
    ::setenv("XAUTHORITY", "", 1);

    MiniX11Broker broker;
    const int disp = broker.start_listening();
    ASSERT_GT(disp, 0);
    const std::string disp_str = "127.0.0.1:" + std::to_string(disp) + ".0";

    int stop_pipe[2]{-1, -1};
    int stats_pipe[2]{-1, -1};
    ASSERT_EQ(::pipe(stop_pipe), 0);
    ASSERT_EQ(::pipe(stats_pipe), 0);

    const pid_t broker_pid = ::fork();
    ASSERT_GE(broker_pid, 0);
    if (broker_pid == 0) {
        ::close(stop_pipe[1]);
        ::close(stats_pipe[0]);
        struct pollfd sp{.fd = stop_pipe[0], .events = POLLIN, .revents = 0};
        const std::int64_t end_t = monotonic_ms() + 15000;
        while (monotonic_ms() < end_t) {
            broker.step(4);
            if (::poll(&sp, 1, 0) > 0) break;
        }
        const std::uint64_t pic = broker.put_image_calls();
        (void)::write(stats_pipe[1], &pic, sizeof(pic));
        ::close(stats_pipe[1]);
        ::close(stop_pipe[0]);
        _exit(0);
    }
    ::close(stop_pipe[0]);
    ::close(stats_pipe[1]);

    SystemDictionary sys_dict;
    ASSERT_TRUE(sys_dict.load_from_memory(embedded::system_dictionary_bytes(), false).has_value());
    UserDictionary user_dict;
    FontEngine font;
    ASSERT_TRUE(font.load_embedded_fallback(embedded::fallback_font_16_bytes()));

    XimServer server(sys_dict, user_dict, font, ImeConfig{}, "flypy");
    ASSERT_TRUE(server.start(disp_str).has_value());

    // Duplicate `@server=flypy` active owner guard
    {
        XimServer dup_server(sys_dict, user_dict, font, ImeConfig{}, "flypy");
        EXPECT_FALSE(dup_server.start(disp_str).has_value());
    }

    X11WireClient cli;
    ASSERT_TRUE(cli.connect_display(disp_str).has_value());
    const std::uint32_t a_srv = cli.intern_atom("@server=flypy");
    const std::uint32_t a_loc = cli.intern_atom("LOCALES");
    const std::uint32_t a_trn = cli.intern_atom("TRANSPORT");
    const std::uint32_t a_xconn = cli.intern_atom("_XIM_XCONNECT");
    const std::uint32_t a_xproto = cli.intern_atom("_XIM_PROTOCOL");

    const std::uint32_t cli_win = cli.create_popup_window(0, 0, 1, 1, true, 0);
    const std::uint32_t focus_win = cli.create_popup_window(200, 200, 400, 200, false, 0);

    auto pump = [&](int loops = 12) {
        for (int i = 0; i < loops; ++i) {
            server.pump_events();
            ::usleep(1000);
        }
    };

    // 1. SelectionRequest for LOCALES & TRANSPORT (with property == None ICCCM fallback!)
    for (std::uint32_t tgt : {a_loc, a_trn}) {
        std::array<std::uint8_t, 32> sreq{};
        sreq[0] = kX11EventSelectionRequest;
        write_le<std::uint32_t>(sreq.data() + 8, server.server_window());
        write_le<std::uint32_t>(sreq.data() + 12, cli_win);
        write_le<std::uint32_t>(sreq.data() + 16, a_srv);
        write_le<std::uint32_t>(sreq.data() + 20, tgt);
        write_le<std::uint32_t>(sreq.data() + 24, kX11None); // property == None -> server uses target!
        (void)cli.send_event(server.server_window(), false, 0, sreq);
    }
    pump();
    {
        const auto p_loc = cli.get_property(cli_win, a_loc, a_loc, 0, 64, true);
        ASSERT_TRUE(p_loc.has_value());
        const std::string loc_s(reinterpret_cast<const char*>(p_loc->data.data()), p_loc->data.size());
        EXPECT_TRUE(loc_s.starts_with("@locale="));
    }

    // 2. Connect little-endian ('l') XIM client and exercise full handshake opcodes + 2 ICs (icid 1 & icid 2)
    {
        std::array<std::uint8_t, 32> xc{};
        xc[0] = kX11EventClientMessage;
        xc[1] = 32;
        write_le<std::uint32_t>(xc.data() + 4, server.server_window());
        write_le<std::uint32_t>(xc.data() + 8, a_xconn);
        write_le<std::uint32_t>(xc.data() + 12, cli_win);
        (void)cli.send_event(server.server_window(), false, 0, xc);
    }
    pump();

    std::uint32_t srv_comm = 0;
    std::array<std::uint8_t, 32> ev{};
    while (cli.poll_next_event(ev)) {
        if ((ev[0] & 0x7Fu) == kX11EventClientMessage && read_le<std::uint32_t>(ev.data() + 8) == a_xconn) {
            srv_comm = read_le<std::uint32_t>(ev.data() + 12);
        }
    }
    ASSERT_NE(srv_comm, 0u);

    auto send_le_xim = [&](const std::vector<std::uint8_t>& pkt) {
        if (pkt.size() <= 20) {
            std::array<std::uint8_t, 32> cm{};
            cm[0] = kX11EventClientMessage;
            cm[1] = 8;
            write_le<std::uint32_t>(cm.data() + 4, srv_comm);
            write_le<std::uint32_t>(cm.data() + 8, a_xproto);
            std::memcpy(cm.data() + 12, pkt.data(), pkt.size());
            (void)cli.send_event(srv_comm, false, 0, cm);
        } else {
            const std::uint32_t pa = cli.intern_atom("_CLI_LE_C2S");
            (void)cli.change_property(srv_comm, pa, kXaString, 8, kX11PropModeAppend,
                                      pkt, static_cast<std::uint32_t>(pkt.size()));
            std::array<std::uint8_t, 32> cm{};
            cm[0] = kX11EventClientMessage;
            cm[1] = 32;
            write_le<std::uint32_t>(cm.data() + 4, srv_comm);
            write_le<std::uint32_t>(cm.data() + 8, a_xproto);
            write_le<std::uint32_t>(cm.data() + 12, static_cast<std::uint32_t>(pkt.size()));
            write_le<std::uint32_t>(cm.data() + 16, pa);
            (void)cli.send_event(srv_comm, false, 0, cm);
        }
    };

    auto drain_le_commits = [&]() -> std::string {
        std::string committed;
        while (cli.poll_next_event(ev)) {
            if ((ev[0] & 0x7Fu) != kX11EventClientMessage) continue;
            if (read_le<std::uint32_t>(ev.data() + 8) != a_xproto) continue;
            std::vector<std::uint8_t> buf;
            if (ev[1] == 8) {
                const std::uint16_t words = read_le<std::uint16_t>(ev.data() + 14);
                const std::size_t plen = 4 + static_cast<std::size_t>(words) * 4u;
                if (plen <= 20) buf.assign(ev.data() + 12, ev.data() + 12 + plen);
            } else if (ev[1] == 32) {
                const std::uint32_t blen = read_le<std::uint32_t>(ev.data() + 12);
                const std::uint32_t patom = read_le<std::uint32_t>(ev.data() + 16);
                const auto p = cli.get_property(cli_win, patom, 0, 0, (blen + 3) / 4 + 4, true);
                if (p.has_value()) buf = std::move(p->data);
            }
            std::size_t off = 0;
            while (off + 4 <= buf.size()) {
                const std::uint8_t op = buf[off];
                const std::size_t plen = 4 + static_cast<std::size_t>(read_le<std::uint16_t>(buf.data() + off + 2)) * 4u;
                if (off + plen > buf.size()) break;
                if (op == xim::kXimCommit && plen >= 14) {
                    const std::uint16_t slen = read_le<std::uint16_t>(buf.data() + off + 10);
                    if (12u + static_cast<std::size_t>(slen) <= plen) {
                        std::string_view raw(reinterpret_cast<const char*>(buf.data() + off + 12), slen);
                        if (raw.starts_with("\x1b%G") && raw.ends_with("\x1b%@")) {
                            raw.remove_prefix(3);
                            raw.remove_suffix(3);
                        }
                        committed.append(raw);
                    }
                }
                off += plen;
            }
        }
        return committed;
    };

    // XIM_CONNECT ('l' = 0x6c), XIM_OPEN, XIM_QUERY_EXTENSION, XIM_ENCODING_NEGOTIATION ("UTF8_STRING"), XIM_GET_IM_VALUES
    {
        xim::XimWriter w(false);
        w.put_u8(0x6Cu); w.put_u8(0); w.put_u16(1); w.put_u16(0); w.put_u16(0);
        send_le_xim(w.finalize_packet(xim::kXimConnect));
    }
    {
        xim::XimWriter w(false);
        constexpr std::string_view kLoc = "C.UTF-8";
        w.put_u8(static_cast<std::uint8_t>(kLoc.size()));
        w.put_bytes(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(kLoc.data()), kLoc.size()));
        w.pad_to_4();
        send_le_xim(w.finalize_packet(xim::kXimOpen));
    }
    {
        xim::XimWriter w(false);
        w.put_u16(1); w.put_u16(0);
        send_le_xim(w.finalize_packet(xim::kXimQueryExtension));
    }
    {
        // Negotiate UTF8_STRING so send_xim_commit exercises the direct UTF-8 commit path too!
        xim::XimWriter enc_list(false);
        constexpr std::string_view kUtf8 = "UTF8_STRING";
        enc_list.put_u8(static_cast<std::uint8_t>(kUtf8.size()));
        enc_list.put_bytes(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(kUtf8.data()), kUtf8.size()));
        xim::XimWriter w(false);
        w.put_u16(1);
        w.put_u16(static_cast<std::uint16_t>(enc_list.body().size()));
        w.put_bytes(enc_list.body());
        w.pad_to_4();
        w.put_u16(0); w.put_u16(0);
        send_le_xim(w.finalize_packet(xim::kXimEncodingNegotiation));
    }
    {
        xim::XimWriter w(false);
        w.put_u16(1); w.put_u16(2); w.put_u16(xim::kImAttrQueryInputStyle);
        send_le_xim(w.finalize_packet(xim::kXimGetImValues));
    }
    // Create 2 ICs (icid = 1 and icid = 2) + XIM_SET_IC_VALUES + XIM_GET_IC_VALUES
    for (int i = 0; i < 2; ++i) {
        xim::XimWriter attrs(false);
        attrs.put_u16(xim::kIcAttrInputStyle); attrs.put_u16(4);
        attrs.put_u32(xim::kXIMPreeditPosition | xim::kXIMStatusNothing);
        attrs.put_u16(xim::kIcAttrFocusWindow); attrs.put_u16(4); attrs.put_u32(focus_win);
        xim::XimWriter w(false);
        w.put_u16(1); w.put_u16(static_cast<std::uint16_t>(attrs.body().size()));
        w.put_bytes(attrs.body());
        send_le_xim(w.finalize_packet(xim::kXimCreateIc));
    }
    {
        xim::XimWriter nest(false);
        nest.put_u16(xim::kIcAttrSpotLocation); nest.put_u16(4); nest.put_i16(1880); nest.put_i16(1060);
        xim::XimWriter attrs(false);
        attrs.put_u16(xim::kIcAttrPreeditAttributes);
        attrs.put_u16(static_cast<std::uint16_t>(nest.body().size()));
        attrs.put_bytes(nest.body());
        xim::XimWriter w(false);
        w.put_u16(1); w.put_u16(2); w.put_u16(static_cast<std::uint16_t>(attrs.body().size())); w.put_u16(0);
        w.put_bytes(attrs.body());
        send_le_xim(w.finalize_packet(xim::kXimSetIcValues));
    }
    {
        xim::XimWriter w(false);
        w.put_u16(1); w.put_u16(2); w.put_u16(4);
        w.put_u16(xim::kIcAttrInputStyle); w.put_u16(xim::kIcAttrFilterEvents);
        send_le_xim(w.finalize_packet(xim::kXimGetIcValues));
    }
    pump(20);
    (void)drain_le_commits();

    auto send_le_key = [&](std::uint16_t icid, std::uint8_t ev_type, std::uint8_t kc,
                           std::uint16_t st, std::uint32_t t_ms) {
        std::array<std::uint8_t, 32> xev{};
        xev[0] = ev_type;
        xev[1] = kc;
        write_le<std::uint32_t>(xev.data() + 4, t_ms);
        write_le<std::uint32_t>(xev.data() + 12, focus_win);
        write_le<std::uint16_t>(xev.data() + 28, st);

        xim::XimWriter w(false);
        w.put_u16(1); w.put_u16(icid); w.put_u16(xim::kXimSynchronous); w.put_u16(1);
        w.put_bytes(xev);
        send_le_xim(w.finalize_packet(xim::kXimForwardEvent));
    };

    // 3. Multi-IC KeyRelease non-hijacking (M9) + Expose redraw + root ConfigureNotify screen resize (M12)
    {
        // Send ConfigureNotify on root window (e.g. VNC resize to 1024x768)
        std::array<std::uint8_t, 32> cfg_ev{};
        cfg_ev[0] = kX11EventConfigureNotify;
        write_le<std::uint32_t>(cfg_ev.data() + 4, cli.root_window());
        write_le<std::uint32_t>(cfg_ev.data() + 8, cli.root_window());
        write_le<std::uint16_t>(cfg_ev.data() + 20, 1024);
        write_le<std::uint16_t>(cfg_ev.data() + 22, 768);
        (void)cli.send_event(cli.root_window(), false, kX11StructureNotifyMask, cfg_ev);

        // Compose "xn" on IC 2 -> popup maps
        send_le_key(2, kX11EventKeyPress, 33 /* 'x' */, 0, 100);
        send_le_key(2, kX11EventKeyPress, 23 /* 'n' */, 0, 110);
        pump(15);
        EXPECT_TRUE(server.is_popup_mapped());

        // Trigger Expose on popup window -> exercises redraw_popup() + PutImage!
        std::array<std::uint8_t, 32> exp_ev{};
        exp_ev[0] = kX11EventExpose;
        write_le<std::uint32_t>(exp_ev.data() + 4, server.popup_window());
        (void)cli.send_event(server.popup_window(), false, kX11ExposureMask, exp_ev);

        // Trailing KeyRelease on unfocused IC 1 MUST NOT steal popup ownership from IC 2!
        send_le_key(1, kX11EventKeyRelease, 33, 0, 120);
        pump(10);
        EXPECT_TRUE(server.is_popup_mapped());

        // Now UNSET_IC_FOCUS on IC 2 MUST hide the popup cleanly!
        xim::XimWriter u(false);
        u.put_u16(1); u.put_u16(2);
        send_le_xim(u.finalize_packet(xim::kXimUnsetIcFocus));
        pump(10);
        EXPECT_FALSE(server.is_popup_mapped());
    }

    // 4. Numpad candidate selection (`XK_KP_1`, kc=80 + Mod2Mask) & smart decimal (`XK_KP_1` + `XK_KP_Decimal`, kc=82) (M8)
    {
        send_le_key(2, kX11EventKeyPress, 80 /* KP_1 */, kX11Mod2Mask, 200);
        pump(10);
        EXPECT_FALSE(drain_le_commits().empty()); // Selected candidate #1 of "xn" ("小") via Numpad 1!

        // Numpad '1' passes through in IdleChinese and arms digit context so Numpad '.' stays ASCII '.' (not "。")!
        send_le_key(2, kX11EventKeyPress, 80 /* KP_1 */, kX11Mod2Mask, 210);
        send_le_key(2, kX11EventKeyPress, 82 /* KP_Decimal */, kX11Mod2Mask, 220);
        pump(10);
        EXPECT_EQ(drain_le_commits(), ""); // Both passed through as unconsumed ASCII '1' and '.' (not Chinese "。")!
    }

    // 5. CapsLock (`kX11LockMask`), `<250ms` `Shift+'a'` chord, auto-repeat Shift, and `Ctrl+\` mode toggle (M10)
    {
        // CapsLock ON + 'c' (kc=12) -> 'C' enters TempEnglish; Shift+CapsLock + 'c' -> 'c' ("Cc"); Space commits "Cc"!
        send_le_key(2, kX11EventKeyPress, 12 /* 'c' */, kX11LockMask, 300);
        send_le_key(2, kX11EventKeyPress, 12 /* 'c' */, kX11LockMask | kX11ShiftMask, 310);
        send_le_key(2, kX11EventKeyPress, 46 /* ' ' */, kX11LockMask, 320);
        pump(15);
        EXPECT_EQ(drain_le_commits(), "Cc");

        // `<250ms` Shift + 'a' combo and hardware auto-repeat Shift MUST NOT switch to DirectEnglish
        send_le_key(2, kX11EventKeyPress, 50 /* Shift_L */, 0, 400);
        send_le_key(2, kX11EventKeyPress, 10 /* 'a' */, kX11ShiftMask, 450); // Shift+A -> TempEnglish "A"
        send_le_key(2, kX11EventKeyRelease, 50, kX11ShiftMask, 480);         // <250ms release after 'a' -> NOT ShiftTap!
        send_le_key(2, kX11EventKeyPress, 46 /* ' ' */, 0, 490);
        pump(15);
        EXPECT_EQ(drain_le_commits(), "A");

        // Hardware auto-repeat Shift: KeyPress(500), initial repeat delay >250ms -> KeyRelease(820)+KeyPress(820),
        // followed by fast 30ms repeat KeyRelease(850) -> MUST NOT trigger ShiftTap!
        send_le_key(2, kX11EventKeyPress, 50, 0, 500);
        send_le_key(2, kX11EventKeyRelease, 50, kX11ShiftMask, 820);
        send_le_key(2, kX11EventKeyPress, 50, kX11ShiftMask, 820);
        send_le_key(2, kX11EventKeyRelease, 50, kX11ShiftMask, 850);
        // Verify still in Chinese mode via `Ctrl+\` (kc=58, kX11ControlMask): toggles Chinese -> English -> Chinese!
        send_le_key(2, kX11EventKeyPress, 58 /* '\\' */, kX11ControlMask, 900); // -> DirectEnglish
        send_le_key(2, kX11EventKeyPress, 33 /* 'x' */, 0, 910);                // Passes through in English
        pump(12);
        EXPECT_FALSE(server.is_popup_mapped());
        send_le_key(2, kX11EventKeyPress, 58 /* '\\' */, kX11ControlMask, 920); // -> IdleChinese
        pump(10);
        (void)drain_le_commits();
    }

    // 6. Regression for H7: Cross 65,536 X11 requests (`seq_` 16-bit wraparound 0xFFFF -> 0x0000 -> 0x0001)
    //    First test X11WireClient directly across >65,540 requests + sync GetSelectionOwner round-trips at wrap!
    {
        // Batch ~65,530 fast 12-byte DeleteProperty requests on `cli` in large socket writes,
        // or call `cli.delete_property` 65,532 times (loopback non-blocking socket takes ~90ms for 65k 12B writes),
        // then perform synchronous `get_selection_owner` across 65,534..65,540 (hitting low16 == 0x0000)!
        for (int i = 0; i < 65530; ++i) {
            ASSERT_TRUE(cli.delete_property(cli_win, a_loc));
        }
        for (int i = 0; i < 15; ++i) {
            EXPECT_EQ(cli.get_selection_owner(a_srv), server.server_window());
        }

        // Verify XimServer continues committing synchronously cleanly after heavy traffic
        send_le_key(2, kX11EventKeyPress, 33 /* 'x' */, 0, 700);
        send_le_key(2, kX11EventKeyPress, 23 /* 'n' */, 0, 710);
        pump(15);
        ASSERT_TRUE(server.is_popup_mapped());
        send_le_key(2, kX11EventKeyPress, 46 /* ' ' */, 0, 720);
        pump(15);
        EXPECT_EQ(drain_le_commits(), "小");

        // Start a new composition and destroy client comm window -> DestroyNotify must hide popup!
        send_le_key(2, kX11EventKeyPress, 33 /* 'x' */, 0, 730);
        pump(12);
        EXPECT_TRUE(server.is_popup_mapped());
        (void)cli.destroy_window(cli_win);
        pump(15);
        EXPECT_FALSE(server.is_popup_mapped());
    }

    server.shutdown();
    cli.disconnect();

    ::close(stop_pipe[1]);
    std::uint64_t put_images = 0;
    (void)::read(stats_pipe[0], &put_images, sizeof(put_images));
    ::close(stats_pipe[0]);
    (void)::waitpid(broker_pid, nullptr, 0);
    EXPECT_GT(put_images, 0u);

    if (had_xa) ::setenv("XAUTHORITY", saved_xa.c_str(), 1);
    else ::unsetenv("XAUTHORITY");
}

#ifdef FLYPY_HAS_HOST_LIBX11
FLYPY_TEST(E2EXim, LiveHostLibX11XOpenImAndXutf8LookupStringInterop) {
    // End-to-end closed-loop interoperability test against REAL /usr/lib64/libX11.so.6!
    ::setenv("XAUTHORITY", "", 1);
    ::unsetenv("XMODIFIERS");

    MiniX11Broker broker;
    const int disp = broker.start_listening();
    ASSERT_GT(disp, 0);
    const std::string disp_str = "127.0.0.1:" + std::to_string(disp) + ".0";

    int ready_pipe[2]{-1, -1};
    ASSERT_EQ(::pipe(ready_pipe), 0);

    // Fork single-threaded child hosting BOTH MiniX11Broker AND XimServer!
    const pid_t child_pid = ::fork();
    ASSERT_GE(child_pid, 0);
    if (child_pid == 0) {
        ::close(ready_pipe[0]);
        // Fork grand-child for broker so XimServer.start() can synchronously handshake
        const pid_t bpid = ::fork();
        if (bpid == 0) {
            const std::int64_t deadline = monotonic_ms() + 8000;
            while (monotonic_ms() < deadline) {
                broker.step(5);
            }
            _exit(0);
        }

        SystemDictionary sys_dict;
        (void)sys_dict.load_from_memory(embedded::system_dictionary_bytes(), false);
        UserDictionary user_dict;
        FontEngine font;
        (void)font.load_embedded_fallback(embedded::fallback_font_16_bytes());

        XimServer server(sys_dict, user_dict, font, ImeConfig{}, "flypy");
        if (!server.start(disp_str).has_value()) {
            ::kill(bpid, SIGTERM);
            _exit(2);
        }
        const char ok = 'R';
        (void)::write(ready_pipe[1], &ok, 1);
        ::close(ready_pipe[1]);

        const std::int64_t deadline = monotonic_ms() + 6000;
        while (monotonic_ms() < deadline && server.is_running()) {
            server.pump_events();
            ::usleep(1000);
        }
        server.shutdown();
        ::kill(bpid, SIGTERM);
        (void)::waitpid(bpid, nullptr, 0);
        _exit(0);
    }
    ::close(ready_pipe[1]);
    char rch = 0;
    ASSERT_EQ(::read(ready_pipe[0], &rch, 1), 1);
    ::close(ready_pipe[0]);
    ASSERT_EQ(rch, 'R');

    // Configure UTF-8 locale and XMODIFIERS="@im=flypy" for real libX11!
    const char* loc = std::setlocale(LC_ALL, "zh_CN.UTF-8");
    if (!loc) loc = std::setlocale(LC_ALL, "en_US.UTF-8");
    if (!loc) loc = std::setlocale(LC_ALL, "C.UTF-8");
    ASSERT_TRUE(loc != nullptr);
    ASSERT_TRUE(XSupportsLocale());
    ASSERT_TRUE(XSetLocaleModifiers("@im=flypy") != nullptr);

    Display* dpy = XOpenDisplay(disp_str.c_str());
    ASSERT_TRUE(dpy != nullptr);

    XIM xim = XOpenIM(dpy, nullptr, nullptr, nullptr);
    ASSERT_TRUE(xim != nullptr);

    Window win = XCreateSimpleWindow(dpy, DefaultRootWindow(dpy), 100, 100, 400, 300, 0, 0, 0);
    XIC xic = XCreateIC(xim,
                        XNInputStyle, XIMPreeditNothing | XIMStatusNothing,
                        XNClientWindow, win,
                        XNFocusWindow, win,
                        nullptr);
    ASSERT_TRUE(xic != nullptr);
    XSetICFocus(xic);
    XSync(dpy, False);

    // Pump initial ClientMessage(XIM_SET_EVENT_MASK = 37) into libX11's internal XFilterEvent handler!
    for (int wait_i = 0; wait_i < 30; ++wait_i) {
        while (XPending(dpy) > 0) {
            XEvent ev{};
            XNextEvent(dpy, &ev);
            (void)XFilterEvent(&ev, None);
        }
        ::usleep(2000);
    }

    auto type_via_xlib = [&](std::string_view ascii_keys) -> std::string {
        std::string committed;
        Time t = 5000;
        for (char ch : ascii_keys) {
            unsigned int kc = 0;
            if (ch >= 'a' && ch <= 'z') kc = static_cast<unsigned int>(10 + (ch - 'a'));
            else if (ch >= '0' && ch <= '9') kc = static_cast<unsigned int>(36 + (ch - '0'));
            else if (ch == ' ') kc = 46;
            else if (ch == '=') kc = 55;
            else continue;

            XEvent kev{};
            kev.xkey.type = KeyPress;
            kev.xkey.display = dpy;
            kev.xkey.window = win;
            kev.xkey.root = DefaultRootWindow(dpy);
            kev.xkey.time = (t += 15);
            kev.xkey.keycode = kc;
            kev.xkey.state = 0;
            kev.xkey.same_screen = True;

            // XFilterEvent returns True when XIM intercepts the key!
            const Bool filtered = XFilterEvent(&kev, win);
            EXPECT_TRUE(filtered == True);
            XFlush(dpy);

            // Pump resulting XIM_COMMIT / XIM_SYNC_REPLY ClientMessages and read fabricated KeyPress
            for (int spin = 0; spin < 40; ++spin) {
                while (XPending(dpy) > 0) {
                    XEvent rev{};
                    XNextEvent(dpy, &rev);
                    if (XFilterEvent(&rev, None)) {
                        continue;
                    }
                    if (rev.type == KeyPress) {
                        char utf8_buf[256]{};
                        KeySym ksym = 0;
                        Status st = 0;
                        const int n = Xutf8LookupString(xic, &rev.xkey, utf8_buf, sizeof(utf8_buf) - 1, &ksym, &st);
                        if ((st == XLookupChars || st == XLookupBoth) && n > 0) {
                            committed.append(utf8_buf, static_cast<std::size_t>(n));
                        }
                    }
                }
                if ((ch == ' ' || (ch >= '1' && ch <= '9')) && !committed.empty()) break;
                ::usleep(1500);
            }
        }
        return committed;
    };

    // 1. BMP phrase commit through real libX11 Compound Text decoder
    EXPECT_EQ(type_via_xlib("xnheulpb "), "小鹤双拼");
    EXPECT_EQ(type_via_xlib("pcdekk "), "跑得快");

    // 2. Plane-2 ExtB 4-byte UTF-8 Hanzi ("𫫇" U+2BAC7 -> reading "e" -> "ee")
    //    Flip pages via '=' and select exact slot through real libX11 Xutf8LookupString!
    {
        SystemDictionary local_dict;
        (void)local_dict.load_from_memory(embedded::system_dictionary_bytes(), false);
        BigramBeamDecoder dec(local_dict);
        const auto ee_cands = dec.decode("ee");
        int rank = -1;
        for (std::size_t i = 0; i < ee_cands.size(); ++i) {
            if (ee_cands[i].text == "𫫇") { rank = static_cast<int>(i); break; }
        }
        ASSERT_GE(rank, 0);
        const int pages = rank / 5;
        const int slot = (rank % 5) + 1;
        std::string seq = "ee";
        seq.append(static_cast<std::size_t>(pages), '=');
        seq.push_back(static_cast<char>('0' + slot));
        EXPECT_EQ(type_via_xlib(seq), "𫫇");
        EXPECT_EQ(type_via_xlib("woaivsgo "), "我爱中国");
    }

    XDestroyIC(xic);
    XCloseIM(xim);
    XDestroyWindow(dpy, win);
    XCloseDisplay(dpy);

    ::kill(child_pid, SIGTERM);
    (void)::waitpid(child_pid, nullptr, 0);
}
#endif
