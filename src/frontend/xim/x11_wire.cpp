#include "frontend/xim/x11_wire.hpp"
#include "core/platform_nosudo.hpp"

#include <algorithm>
#include <bit>
#include <cerrno>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

namespace flypy {

std::expected<ParsedX11Display, std::string>
parse_x11_display(std::string_view display_str) {
    if (display_str.empty()) {
        const char* env_d = std::getenv("DISPLAY");
        if (env_d == nullptr || env_d[0] == '\0') {
            return std::unexpected("DISPLAY environment variable is not set");
        }
        display_str = env_d;
    }

    const auto colon = display_str.rfind(':');
    if (colon == std::string_view::npos || colon + 1 >= display_str.size()) {
        return std::unexpected("Invalid X11 DISPLAY format: " + std::string(display_str));
    }

    ParsedX11Display out;
    out.host = std::string(display_str.substr(0, colon));
    std::string_view tail = display_str.substr(colon + 1);

    const auto dot = tail.find('.');
    std::string_view disp_part = (dot == std::string_view::npos) ? tail : tail.substr(0, dot);
    std::string_view scr_part = (dot == std::string_view::npos) ? std::string_view("0") : tail.substr(dot + 1);

    if (disp_part.empty()) {
        return std::unexpected("Empty display number in DISPLAY");
    }
    char* endp = nullptr;
    const std::string disp_s(disp_part);
    const long dn = std::strtol(disp_s.c_str(), &endp, 10);
    if (endp == disp_s.c_str() || *endp != '\0' || dn < 0 || dn > 9999) {
        return std::unexpected("Invalid display number in DISPLAY: " + disp_s);
    }
    out.display_num = static_cast<int>(dn);

    if (!scr_part.empty()) {
        const std::string scr_s(scr_part);
        const long sn = std::strtol(scr_s.c_str(), &endp, 10);
        if (endp == scr_s.c_str() || *endp != '\0' || sn < 0 || sn > 64) {
            return std::unexpected("Invalid screen number in DISPLAY: " + scr_s);
        }
        out.screen_num = static_cast<int>(sn);
    }

    if (out.host.empty() || out.host == "unix") {
        out.use_unix_socket = true;
        out.is_loopback = true;
    } else {
        out.use_unix_socket = false;
        out.is_loopback = (out.host == "localhost" || out.host == "127.0.0.1" ||
                           out.host == "::1" || out.host == "[::1]");
    }
    return out;
}

std::optional<XauthCookie>
find_xauthority_cookie(const ParsedX11Display& disp,
                       std::string_view xauth_file_path,
                       std::string_view local_nodename_override) {
    std::string path;
    if (!xauth_file_path.empty()) {
        path = std::string(xauth_file_path);
    } else if (const char* env_xa = std::getenv("XAUTHORITY"); env_xa != nullptr) {
        if (env_xa[0] == '\0') {
            return std::nullopt; // Explicitly disabled Xauthority
        }
        path = env_xa;
    } else {
        path = get_home_dir() + "/.Xauthority";
    }

    std::ifstream ifs(path, std::ios::binary);
    if (!ifs.is_open()) {
        return std::nullopt;
    }
    std::vector<std::uint8_t> buf((std::istreambuf_iterator<char>(ifs)),
                                  std::istreambuf_iterator<char>());

    const std::string disp_num_str = std::to_string(disp.display_num);
    const std::string nodename = local_nodename_override.empty()
                                     ? get_local_nodename()
                                     : std::string(local_nodename_override);

    // Pre-resolve non-loopback host endpoints if needed for FamilyInternet matching
    std::vector<ResolvedEndpoint> target_ips;
    if (!disp.is_loopback && !disp.host.empty()) {
        if (auto eps = resolve_host_nosudo(disp.host); eps.has_value()) {
            target_ips = std::move(*eps);
        }
    }

    constexpr std::uint16_t kFamilyInternet = 0;
    constexpr std::uint16_t kFamilyInternet6 = 6;
    constexpr std::uint16_t kFamilyLocal = 256;
    constexpr std::uint16_t kFamilyWild = 65535;

    std::optional<XauthCookie> fallback_match;
    std::size_t off = 0;

    auto read_chunk = [&](std::span<const std::uint8_t>& out_chunk) -> bool {
        if (off + 2 > buf.size()) return false;
        const std::uint16_t len = read_be<std::uint16_t>(buf.data() + off);
        off += 2;
        if (off + len > buf.size()) return false;
        out_chunk = std::span<const std::uint8_t>(buf.data() + off, len);
        off += len;
        return true;
    };

    while (off + 2 <= buf.size()) {
        const std::uint16_t family = read_be<std::uint16_t>(buf.data() + off);
        off += 2;

        std::span<const std::uint8_t> addr_sp, num_sp, name_sp, data_sp;
        if (!read_chunk(addr_sp) || !read_chunk(num_sp) || !read_chunk(name_sp) || !read_chunk(data_sp)) {
            break;
        }

        const std::string_view num_sv(reinterpret_cast<const char*>(num_sp.data()), num_sp.size());
        const std::string_view name_sv(reinterpret_cast<const char*>(name_sp.data()), name_sp.size());
        const std::string_view addr_sv(reinterpret_cast<const char*>(addr_sp.data()), addr_sp.size());

        // Display number (stripped of .screen!) must match or be wildcard ""
        if (!num_sv.empty() && num_sv != disp_num_str) {
            continue;
        }

        bool addr_matches = false;
        if (family == kFamilyWild) {
            addr_matches = true;
        } else if (disp.is_loopback) {
            // Crucial for CentOS 7 `ssh -X`: DISPLAY is `localhost:10.0` (TCP 127.0.0.1:6010),
            // while sshd writes FamilyLocal (256) + uname().nodename + "10"!
            if (family == kFamilyLocal) {
                addr_matches = (addr_sv.empty() || addr_sv == nodename || addr_sv == "localhost" ||
                                nodename.starts_with(std::string(addr_sv) + ".") ||
                                addr_sv.starts_with(nodename + "."));
            } else if (family == kFamilyInternet && addr_sp.size() == 4) {
                addr_matches = (addr_sp[0] == 127 && addr_sp[1] == 0 && addr_sp[2] == 0 && addr_sp[3] == 1);
            } else if (family == kFamilyInternet6 && addr_sp.size() == 16) {
                bool zeros = true;
                for (int i = 0; i < 15; ++i) {
                    if (addr_sp[i] != 0) zeros = false;
                }
                addr_matches = zeros && (addr_sp[15] == 1);
            }
        } else {
            if (family == kFamilyLocal && addr_sv == disp.host) {
                addr_matches = true;
            } else if (family == kFamilyInternet && addr_sp.size() == 4) {
                for (const auto& ep : target_ips) {
                    if (!ep.is_ipv6 && std::memcmp(ep.addr_bytes, addr_sp.data(), 4) == 0) {
                        addr_matches = true;
                        break;
                    }
                }
            } else if (family == kFamilyInternet6 && addr_sp.size() == 16) {
                for (const auto& ep : target_ips) {
                    if (ep.is_ipv6 && std::memcmp(ep.addr_bytes, addr_sp.data(), 16) == 0) {
                        addr_matches = true;
                        break;
                    }
                }
            }
        }

        if (!addr_matches) continue;

        XauthCookie cookie;
        cookie.name = std::string(name_sv);
        cookie.data.assign(data_sp.begin(), data_sp.end());
        if (name_sv == "MIT-MAGIC-COOKIE-1") {
            return cookie;
        }
        if (!fallback_match.has_value()) {
            fallback_match = std::move(cookie);
        }
    }

    return fallback_match;
}

X11WireClient::~X11WireClient() {
    disconnect();
}

void X11WireClient::disconnect() noexcept {
    if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
    }
    atom_cache_.clear();
    event_queue_.clear();
    seq_ = 0;
}

bool X11WireClient::write_all(const void* buf, std::size_t len) noexcept {
    if (fd_ < 0) return false;
    const auto* p = static_cast<const std::uint8_t*>(buf);
    std::size_t done = 0;
    while (done < len) {
        const ssize_t n = ::send(fd_, p + done, len - done, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                struct pollfd pfd{.fd = fd_, .events = POLLOUT, .revents = 0};
                const int pr = ::poll(&pfd, 1, 2000);
                if (pr < 0 && errno == EINTR) continue;
                if (pr <= 0 || (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0) return false;
                continue;
            }
            return false;
        }
        if (n == 0) return false;
        done += static_cast<std::size_t>(n);
    }
    return true;
}

bool X11WireClient::read_exact(void* buf, std::size_t len) noexcept {
    if (fd_ < 0) return false;
    auto* p = static_cast<std::uint8_t*>(buf);
    std::size_t done = 0;
    while (done < len) {
        const ssize_t n = ::recv(fd_, p + done, len - done, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                struct pollfd pfd{.fd = fd_, .events = POLLIN, .revents = 0};
                const int pr = ::poll(&pfd, 1, 3000);
                if (pr < 0 && errno == EINTR) continue;
                if (pr <= 0 || ((pfd.revents & (POLLERR | POLLNVAL)) != 0 && (pfd.revents & POLLIN) == 0)) {
                    return false;
                }
                continue;
            }
            return false;
        }
        if (n == 0) return false;
        done += static_cast<std::size_t>(n);
    }
    return true;
}

std::expected<void, std::string>
X11WireClient::connect_display(std::string_view display_str) {
    disconnect();

    const auto parsed_res = parse_x11_display(display_str);
    if (!parsed_res) {
        return std::unexpected(parsed_res.error());
    }
    const ParsedX11Display& disp = *parsed_res;

    int sock = -1;
    if (disp.use_unix_socket) {
        const std::string sun_path = "/tmp/.X11-unix/X" + std::to_string(disp.display_num);
        // 1. Try filesystem UNIX domain socket (/tmp/.X11-unix/X<N>)
        sock = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (sock >= 0) {
            struct sockaddr_un addr{};
            addr.sun_family = AF_UNIX;
            if (sun_path.size() < sizeof(addr.sun_path)) {
                std::memcpy(addr.sun_path, sun_path.c_str(), sun_path.size() + 1);
                if (::connect(sock, reinterpret_cast<const struct sockaddr*>(&addr), sizeof(addr)) != 0) {
                    ::close(sock);
                    sock = -1;
                }
            } else {
                ::close(sock);
                sock = -1;
            }
        }
        // 2. Fallback to Linux abstract UNIX domain socket ("\0/tmp/.X11-unix/X<N>") when /tmp is isolated/cleaned
        if (sock < 0 && sun_path.size() + 1 < sizeof(sockaddr_un::sun_path)) {
            sock = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
            if (sock >= 0) {
                struct sockaddr_un addr{};
                addr.sun_family = AF_UNIX;
                addr.sun_path[0] = '\0';
                std::memcpy(addr.sun_path + 1, sun_path.data(), sun_path.size());
                const auto alen = static_cast<socklen_t>(
                    offsetof(struct sockaddr_un, sun_path) + 1 + sun_path.size());
                if (::connect(sock, reinterpret_cast<const struct sockaddr*>(&addr), alen) != 0) {
                    ::close(sock);
                    sock = -1;
                }
            }
        }
    }

    // Fallback to TCP 6000+display if TCP display was requested (e.g. `ssh -X` localhost:10.0)
    if (sock < 0 && (!disp.use_unix_socket || disp.host.empty())) {
        const std::string target_host = disp.host.empty() ? "127.0.0.1" : disp.host;
        const auto eps = resolve_host_nosudo(target_host);
        if (eps.has_value()) {
            const auto port = static_cast<std::uint16_t>(6000 + disp.display_num);
            for (const auto& ep : *eps) {
                if (!ep.is_ipv6) {
                    sock = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
                    if (sock < 0) continue;
                    struct sockaddr_in sin{};
                    sin.sin_family = AF_INET;
                    sin.sin_port = htons(port);
                    std::memcpy(&sin.sin_addr, ep.addr_bytes, 4);
                    if (::connect(sock, reinterpret_cast<const struct sockaddr*>(&sin), sizeof(sin)) == 0) {
                        int one = 1;
                        (void)::setsockopt(sock, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
                        break;
                    }
                    ::close(sock);
                    sock = -1;
                } else {
                    sock = ::socket(AF_INET6, SOCK_STREAM | SOCK_CLOEXEC, 0);
                    if (sock < 0) continue;
                    struct sockaddr_in6 sin6{};
                    sin6.sin6_family = AF_INET6;
                    sin6.sin6_port = htons(port);
                    std::memcpy(&sin6.sin6_addr, ep.addr_bytes, 16);
                    if (::connect(sock, reinterpret_cast<const struct sockaddr*>(&sin6), sizeof(sin6)) == 0) {
                        int one = 1;
                        (void)::setsockopt(sock, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
                        break;
                    }
                    ::close(sock);
                    sock = -1;
                }
            }
        }
    }

    if (sock < 0) {
        return std::unexpected("Failed to connect to X11 server socket");
    }
    const int fl = ::fcntl(sock, F_GETFL, 0);
    if (fl >= 0) {
        (void)::fcntl(sock, F_SETFL, fl | O_NONBLOCK);
    }
    fd_ = sock;

    // Build X11 ConnectionSetup request (little-endian 'l' = 0x6c, X11.0)
    const auto auth = find_xauthority_cookie(disp);
    const std::string auth_name = auth ? auth->name : "";
    const std::vector<std::uint8_t> auth_data = auth ? auth->data : std::vector<std::uint8_t>{};

    const auto pad4 = [](std::size_t n) noexcept -> std::size_t { return (4 - (n & 3u)) & 3u; };
    std::vector<std::uint8_t> setup_req(12 + auth_name.size() + pad4(auth_name.size()) +
                                        auth_data.size() + pad4(auth_data.size()),
                                        0);
    setup_req[0] = 0x6Cu; // 'l' LSBFirst
    write_le<std::uint16_t>(setup_req.data() + 2, 11);
    write_le<std::uint16_t>(setup_req.data() + 4, 0);
    write_le<std::uint16_t>(setup_req.data() + 6, static_cast<std::uint16_t>(auth_name.size()));
    write_le<std::uint16_t>(setup_req.data() + 8, static_cast<std::uint16_t>(auth_data.size()));

    std::size_t cur = 12;
    if (!auth_name.empty()) {
        std::memcpy(setup_req.data() + cur, auth_name.data(), auth_name.size());
        cur += auth_name.size() + pad4(auth_name.size());
    }
    if (!auth_data.empty()) {
        std::memcpy(setup_req.data() + cur, auth_data.data(), auth_data.size());
    }

    if (!write_all(setup_req.data(), setup_req.size())) {
        disconnect();
        return std::unexpected("Failed to send X11 ConnectionSetup");
    }

    std::uint8_t hdr8[8]{};
    if (!read_exact(hdr8, 8)) {
        disconnect();
        return std::unexpected("Failed to read X11 ConnectionSetup reply header");
    }

    const std::uint8_t status = hdr8[0];
    const std::uint16_t add_words = read_le<std::uint16_t>(hdr8 + 6);
    std::vector<std::uint8_t> body(static_cast<std::size_t>(add_words) * 4u);
    if (!body.empty() && !read_exact(body.data(), body.size())) {
        disconnect();
        return std::unexpected("Failed to read X11 ConnectionSetup body");
    }

    if (status != 1) {
        const std::uint8_t reason_len = hdr8[1];
        std::string reason;
        if (reason_len <= body.size()) {
            reason.assign(reinterpret_cast<const char*>(body.data()), reason_len);
        }
        disconnect();
        return std::unexpected("X11 server rejected connection: " + reason);
    }

    if (body.size() < 32) {
        disconnect();
        return std::unexpected("Truncated X11 ConnectionSetupSuccess payload");
    }

    resource_id_base_ = read_le<std::uint32_t>(body.data() + 4);
    resource_id_mask_ = read_le<std::uint32_t>(body.data() + 8);
    next_xid_counter_ = 1;
    const std::uint16_t vendor_len = read_le<std::uint16_t>(body.data() + 16);
    const std::uint16_t max_req_words = read_le<std::uint16_t>(body.data() + 18);
    max_request_bytes_ = std::max<std::size_t>(4096, static_cast<std::size_t>(max_req_words) * 4u);

    const std::uint8_t roots_len = body[20];
    const std::uint8_t formats_len = body[21];
    const std::uint8_t image_byte_order = body[22];
    const std::uint8_t default_scanline_pad = body[25];
    min_keycode_ = body[26];
    max_keycode_ = body[27];

    pixel_format_.msb_first = (image_byte_order == 1);
    pixel_format_.scanline_pad = default_scanline_pad;

    std::size_t off = 32 + vendor_len + pad4(vendor_len);
    struct DepthFormatInfo {
        std::uint8_t depth;
        std::uint8_t bpp;
        std::uint8_t pad;
    };
    std::vector<DepthFormatInfo> formats;
    for (std::uint8_t i = 0; i < formats_len && off + 8 <= body.size(); ++i, off += 8) {
        formats.push_back({body[off + 0], body[off + 1], body[off + 2]});
    }

    if (roots_len == 0) {
        disconnect();
        return std::unexpected("X11 server reported 0 screens");
    }

    const int target_scr = (disp.screen_num < roots_len) ? disp.screen_num : 0;
    for (int s = 0; s < roots_len; ++s) {
        if (off + 40 > body.size()) {
            disconnect();
            return std::unexpected("Truncated X11 SCREEN descriptor");
        }
        const std::uint32_t r_win = read_le<std::uint32_t>(body.data() + off + 0);
        const std::uint16_t scr_w = read_le<std::uint16_t>(body.data() + off + 20);
        const std::uint16_t scr_h = read_le<std::uint16_t>(body.data() + off + 22);
        const std::uint32_t r_vis = read_le<std::uint32_t>(body.data() + off + 32);
        const std::uint8_t r_depth = body[off + 38];
        const std::uint8_t n_depths = body[off + 39];
        off += 40;

        if (s == target_scr) {
            root_window_ = r_win;
            screen_width_ = scr_w;
            screen_height_ = scr_h;
            root_visual_ = r_vis;
            root_depth_ = r_depth;
        }

        for (std::uint8_t d = 0; d < n_depths; ++d) {
            if (off + 8 > body.size()) break;
            const std::uint16_t n_vis = read_le<std::uint16_t>(body.data() + off + 2);
            off += 8;
            for (std::uint16_t v = 0; v < n_vis; ++v) {
                if (off + 24 > body.size()) break;
                const std::uint32_t vid = read_le<std::uint32_t>(body.data() + off + 0);
                if (s == target_scr && vid == root_visual_) {
                    pixel_format_.red_mask = read_le<std::uint32_t>(body.data() + off + 8);
                    pixel_format_.green_mask = read_le<std::uint32_t>(body.data() + off + 12);
                    pixel_format_.blue_mask = read_le<std::uint32_t>(body.data() + off + 16);
                }
                off += 24;
            }
        }
    }

    for (const auto& f : formats) {
        if (f.depth == root_depth_) {
            pixel_format_.bits_per_pixel = f.bpp;
            pixel_format_.scanline_pad = f.pad;
            break;
        }
    }

    (void)reload_keyboard_mapping();
    return {};
}

std::uint32_t X11WireClient::allocate_xid() noexcept {
    if (resource_id_mask_ == 0) return next_xid_counter_++;
    const int shift = std::countr_zero(resource_id_mask_);
    const std::uint32_t max_ids = (resource_id_mask_ >> shift);
    const std::uint32_t c = (next_xid_counter_++) & max_ids;
    return resource_id_base_ | ((c << shift) & resource_id_mask_);
}

std::uint64_t X11WireClient::send_request(std::span<const std::uint8_t> req_bytes) {
    if (fd_ < 0) return 0;
    const std::uint64_t cur_seq = ++seq_;
    if (!write_all(req_bytes.data(), req_bytes.size())) {
        disconnect();
        return 0;
    }
    return cur_seq;
}

std::expected<std::vector<std::uint8_t>, std::string>
X11WireClient::wait_for_reply(std::uint64_t expected_seq) {
    if (fd_ < 0 || expected_seq == 0) {
        return std::unexpected("X11 socket disconnected");
    }
    const auto expected_seq16 = static_cast<std::uint16_t>(expected_seq);
    while (fd_ >= 0) {
        std::array<std::uint8_t, 32> pkt{};
        if (!read_exact(pkt.data(), 32)) {
            disconnect();
            return std::unexpected("X11 socket closed while waiting for reply");
        }
        const std::uint8_t type = pkt[0];
        if (type == 1) { // Reply
            const std::uint16_t rseq = read_le<std::uint16_t>(pkt.data() + 2);
            const std::uint32_t extra_words = read_le<std::uint32_t>(pkt.data() + 4);
            std::vector<std::uint8_t> full(32 + static_cast<std::size_t>(extra_words) * 4u);
            std::memcpy(full.data(), pkt.data(), 32);
            if (extra_words > 0) {
                if (!read_exact(full.data() + 32, static_cast<std::size_t>(extra_words) * 4u)) {
                    disconnect();
                    return std::unexpected("X11 socket closed reading reply body");
                }
            }
            if (rseq == expected_seq16) {
                return full;
            }
        } else if (type == 0) { // Error
            const std::uint16_t eseq = read_le<std::uint16_t>(pkt.data() + 2);
            if (eseq == expected_seq16) {
                return std::unexpected("X11 error code " + std::to_string(pkt[1]));
            }
            // Ignore asynchronous errors (e.g. BadWindow from already-closed client windows)
        } else {
            event_queue_.push_back(pkt);
        }
    }
    return std::unexpected("X11 wait_for_reply aborted");
}

bool X11WireClient::poll_next_event(std::array<std::uint8_t, 32>& out_ev) {
    if (!event_queue_.empty()) {
        out_ev = event_queue_.front();
        event_queue_.pop_front();
        return true;
    }
    if (fd_ < 0) return false;

    struct pollfd pfd{.fd = fd_, .events = POLLIN, .revents = 0};
    while (::poll(&pfd, 1, 0) > 0 && (pfd.revents & (POLLIN | POLLHUP | POLLERR)) != 0) {
        std::array<std::uint8_t, 32> pkt{};
        if (!read_exact(pkt.data(), 32)) {
            disconnect();
            return false;
        }
        if (pkt[0] == 0) {
            // Async X11 error — ignore safely
            continue;
        }
        if (pkt[0] == 1) {
            // Unexpected stray reply — drain body
            const std::uint32_t extra = read_le<std::uint32_t>(pkt.data() + 4);
            if (extra > 0) {
                std::vector<std::uint8_t> discard(static_cast<std::size_t>(extra) * 4u);
                if (!read_exact(discard.data(), discard.size())) {
                    disconnect();
                    return false;
                }
            }
            continue;
        }
        event_queue_.push_back(pkt);
        pfd.revents = 0;
    }

    if (!event_queue_.empty()) {
        out_ev = event_queue_.front();
        event_queue_.pop_front();
        return true;
    }
    return false;
}

std::uint32_t X11WireClient::intern_atom(std::string_view name, bool only_if_exists) {
    if (!only_if_exists) {
        if (auto it = atom_cache_.find(std::string(name)); it != atom_cache_.end()) {
            return it->second;
        }
    }
    const std::size_t pad = (4 - (name.size() & 3u)) & 3u;
    const std::size_t total = 8 + name.size() + pad;
    std::vector<std::uint8_t> req(total, 0);
    req[0] = 16; // InternAtom
    req[1] = only_if_exists ? 1 : 0;
    write_le<std::uint16_t>(req.data() + 2, static_cast<std::uint16_t>(total / 4));
    write_le<std::uint16_t>(req.data() + 4, static_cast<std::uint16_t>(name.size()));
    std::memcpy(req.data() + 8, name.data(), name.size());

    const auto s = send_request(req);
    const auto rep = wait_for_reply(s);
    if (!rep) return 0;
    const std::uint32_t atom = read_le<std::uint32_t>(rep->data() + 8);
    if (atom != 0) {
        atom_cache_[std::string(name)] = atom;
    }
    return atom;
}

std::expected<X11PropertyResult, std::string>
X11WireClient::get_property(std::uint32_t window, std::uint32_t property, std::uint32_t type,
                            std::uint32_t long_offset, std::uint32_t long_length, bool delete_prop) {
    std::array<std::uint8_t, 24> req{};
    req[0] = 20; // GetProperty
    req[1] = delete_prop ? 1 : 0;
    write_le<std::uint16_t>(req.data() + 2, 6);
    write_le<std::uint32_t>(req.data() + 4, window);
    write_le<std::uint32_t>(req.data() + 8, property);
    write_le<std::uint32_t>(req.data() + 12, type);
    write_le<std::uint32_t>(req.data() + 16, long_offset);
    write_le<std::uint32_t>(req.data() + 20, long_length);

    const auto s = send_request(req);
    const auto rep = wait_for_reply(s);
    if (!rep) return std::unexpected(rep.error());

    X11PropertyResult out;
    out.format = (*rep)[1];
    out.actual_type = read_le<std::uint32_t>(rep->data() + 8);
    out.bytes_after = read_le<std::uint32_t>(rep->data() + 12);
    const std::uint32_t val_items = read_le<std::uint32_t>(rep->data() + 16);
    const std::size_t item_bytes = (out.format == 8) ? 1 : ((out.format == 16) ? 2 : ((out.format == 32) ? 4 : 0));
    const std::size_t byte_len = static_cast<std::size_t>(val_items) * item_bytes;
    if (32 + byte_len <= rep->size() && byte_len > 0) {
        out.data.assign(rep->begin() + 32, rep->begin() + 32 + static_cast<std::ptrdiff_t>(byte_len));
    }
    return out;
}

bool X11WireClient::change_property(std::uint32_t window, std::uint32_t property, std::uint32_t type,
                                    std::uint8_t format_bits, std::uint8_t mode,
                                    std::span<const std::uint8_t> raw_data, std::uint32_t num_elements) {
    const std::size_t pad = (4 - (raw_data.size() & 3u)) & 3u;
    const std::size_t total = 24 + raw_data.size() + pad;
    std::vector<std::uint8_t> req(total, 0);
    req[0] = 18; // ChangeProperty
    req[1] = mode;
    write_le<std::uint16_t>(req.data() + 2, static_cast<std::uint16_t>(total / 4));
    write_le<std::uint32_t>(req.data() + 4, window);
    write_le<std::uint32_t>(req.data() + 8, property);
    write_le<std::uint32_t>(req.data() + 12, type);
    req[16] = format_bits;
    write_le<std::uint32_t>(req.data() + 20, num_elements);
    if (!raw_data.empty()) {
        std::memcpy(req.data() + 24, raw_data.data(), raw_data.size());
    }
    return send_request(req) != 0;
}

bool X11WireClient::delete_property(std::uint32_t window, std::uint32_t property) {
    std::array<std::uint8_t, 12> req{};
    req[0] = 19; // DeleteProperty
    write_le<std::uint16_t>(req.data() + 2, 3);
    write_le<std::uint32_t>(req.data() + 4, window);
    write_le<std::uint32_t>(req.data() + 8, property);
    return send_request(req) != 0;
}

bool X11WireClient::set_selection_owner(std::uint32_t owner_win, std::uint32_t selection_atom,
                                        std::uint32_t timestamp) {
    std::array<std::uint8_t, 16> req{};
    req[0] = 22; // SetSelectionOwner
    write_le<std::uint16_t>(req.data() + 2, 4);
    write_le<std::uint32_t>(req.data() + 4, owner_win);
    write_le<std::uint32_t>(req.data() + 8, selection_atom);
    write_le<std::uint32_t>(req.data() + 12, timestamp);
    return send_request(req) != 0;
}

std::uint32_t X11WireClient::get_selection_owner(std::uint32_t selection_atom) {
    std::array<std::uint8_t, 8> req{};
    req[0] = 23; // GetSelectionOwner
    write_le<std::uint16_t>(req.data() + 2, 2);
    write_le<std::uint32_t>(req.data() + 4, selection_atom);
    const auto s = send_request(req);
    const auto rep = wait_for_reply(s);
    if (!rep) return 0;
    return read_le<std::uint32_t>(rep->data() + 8);
}

bool X11WireClient::send_event(std::uint32_t dest_win, bool propagate, std::uint32_t event_mask,
                               std::span<const std::uint8_t, 32> ev32) {
    std::array<std::uint8_t, 44> req{};
    req[0] = 25; // SendEvent
    req[1] = propagate ? 1 : 0;
    write_le<std::uint16_t>(req.data() + 2, 11);
    write_le<std::uint32_t>(req.data() + 4, dest_win);
    write_le<std::uint32_t>(req.data() + 8, event_mask);
    std::memcpy(req.data() + 12, ev32.data(), 32);
    return send_request(req) != 0;
}

bool X11WireClient::grab_server() {
    std::array<std::uint8_t, 4> req{36, 0, 1, 0}; // GrabServer = 36
    return send_request(req) != 0;
}

bool X11WireClient::ungrab_server() {
    std::array<std::uint8_t, 4> req{37, 0, 1, 0}; // UngrabServer = 37
    return send_request(req) != 0;
}

bool X11WireClient::select_input(std::uint32_t window, std::uint32_t event_mask) {
    std::array<std::uint8_t, 16> req{};
    req[0] = 2; // ChangeWindowAttributes
    write_le<std::uint16_t>(req.data() + 2, 4);
    write_le<std::uint32_t>(req.data() + 4, window);
    write_le<std::uint32_t>(req.data() + 8, 0x00000800u); // CWEventMask
    write_le<std::uint32_t>(req.data() + 12, event_mask);
    return send_request(req) != 0;
}

std::uint32_t X11WireClient::create_popup_window(int x, int y, int width, int height,
                                                 bool override_redirect, std::uint32_t event_mask) {
    const std::uint32_t wid = allocate_xid();
    // Attributes in strict bit order: CWBackPixel (0x2), CWBorderPixel (0x8), CWOverrideRedirect (0x200), CWEventMask (0x800)
    constexpr std::uint32_t kMask = 0x0002u | 0x0008u | 0x0200u | 0x0800u;
    std::array<std::uint8_t, 32 + 16> req{};
    req[0] = 1; // CreateWindow
    req[1] = root_depth_;
    write_le<std::uint16_t>(req.data() + 2, 12);
    write_le<std::uint32_t>(req.data() + 4, wid);
    write_le<std::uint32_t>(req.data() + 8, root_window_);
    write_le<std::int16_t>(req.data() + 12, static_cast<std::int16_t>(x));
    write_le<std::int16_t>(req.data() + 14, static_cast<std::int16_t>(y));
    write_le<std::uint16_t>(req.data() + 16, static_cast<std::uint16_t>(std::max(1, width)));
    write_le<std::uint16_t>(req.data() + 18, static_cast<std::uint16_t>(std::max(1, height)));
    write_le<std::uint16_t>(req.data() + 20, 0); // border-width = 0
    write_le<std::uint16_t>(req.data() + 22, 1); // InputOutput = 1
    write_le<std::uint32_t>(req.data() + 24, root_visual_);
    write_le<std::uint32_t>(req.data() + 28, kMask);
    write_le<std::uint32_t>(req.data() + 32, 0); // back_pixel = 0
    write_le<std::uint32_t>(req.data() + 36, 0); // border_pixel = 0
    write_le<std::uint32_t>(req.data() + 40, override_redirect ? 1u : 0u);
    write_le<std::uint32_t>(req.data() + 44, event_mask);

    if (send_request(req) == 0) return 0;
    return wid;
}

bool X11WireClient::destroy_window(std::uint32_t window) {
    std::array<std::uint8_t, 8> req{};
    req[0] = 4; // DestroyWindow
    write_le<std::uint16_t>(req.data() + 2, 2);
    write_le<std::uint32_t>(req.data() + 4, window);
    return send_request(req) != 0;
}

bool X11WireClient::map_window(std::uint32_t window) {
    std::array<std::uint8_t, 8> req{};
    req[0] = 8; // MapWindow
    write_le<std::uint16_t>(req.data() + 2, 2);
    write_le<std::uint32_t>(req.data() + 4, window);
    return send_request(req) != 0;
}

bool X11WireClient::unmap_window(std::uint32_t window) {
    std::array<std::uint8_t, 8> req{};
    req[0] = 10; // UnmapWindow
    write_le<std::uint16_t>(req.data() + 2, 2);
    write_le<std::uint32_t>(req.data() + 4, window);
    return send_request(req) != 0;
}

bool X11WireClient::configure_window_above(std::uint32_t window, int x, int y, int width, int height) {
    // CWX (0x1) | CWY (0x2) | CWWidth (0x4) | CWHeight (0x8) | CWStackMode (0x40)
    constexpr std::uint16_t kMask = 0x0001u | 0x0002u | 0x0004u | 0x0008u | 0x0040u;
    std::array<std::uint8_t, 12 + 20> req{};
    req[0] = 12; // ConfigureWindow
    write_le<std::uint16_t>(req.data() + 2, 8);
    write_le<std::uint32_t>(req.data() + 4, window);
    write_le<std::uint16_t>(req.data() + 8, kMask);
    write_le<std::int32_t>(req.data() + 12, x);
    write_le<std::int32_t>(req.data() + 16, y);
    write_le<std::uint32_t>(req.data() + 20, static_cast<std::uint32_t>(std::max(1, width)));
    write_le<std::uint32_t>(req.data() + 24, static_cast<std::uint32_t>(std::max(1, height)));
    write_le<std::uint32_t>(req.data() + 28, 0); // Above = 0
    return send_request(req) != 0;
}

std::uint32_t X11WireClient::create_gc(std::uint32_t drawable) {
    const std::uint32_t gc = allocate_xid();
    std::array<std::uint8_t, 16> req{};
    req[0] = 55; // CreateGC
    write_le<std::uint16_t>(req.data() + 2, 4);
    write_le<std::uint32_t>(req.data() + 4, gc);
    write_le<std::uint32_t>(req.data() + 8, drawable);
    write_le<std::uint32_t>(req.data() + 12, 0); // value-mask = 0
    if (send_request(req) == 0) return 0;
    return gc;
}

bool X11WireClient::free_gc(std::uint32_t gc) {
    std::array<std::uint8_t, 8> req{};
    req[0] = 60; // FreeGC
    write_le<std::uint16_t>(req.data() + 2, 2);
    write_le<std::uint32_t>(req.data() + 4, gc);
    return send_request(req) != 0;
}

bool X11WireClient::put_image_zpixmap(std::uint32_t drawable, std::uint32_t gc,
                                      int width, int height, int dst_x, int dst_y,
                                      std::span<const std::uint8_t> zpixmap_data) {
    if (width <= 0 || height <= 0 || zpixmap_data.empty()) return false;
    const std::size_t row_stride = zpixmap_data.size() / static_cast<std::size_t>(height);
    if (row_stride == 0) return false;

    const std::size_t max_payload = (max_request_bytes_ > 64) ? (max_request_bytes_ - 32) : 4096;
    const int rows_per_strip = std::max(1, static_cast<int>(max_payload / row_stride));

    for (int y = 0; y < height; y += rows_per_strip) {
        const int chunk_h = std::min(rows_per_strip, height - y);
        const std::size_t chunk_bytes = static_cast<std::size_t>(chunk_h) * row_stride;
        const std::size_t pad = (4 - (chunk_bytes & 3u)) & 3u;
        const std::size_t total = 24 + chunk_bytes + pad;

        std::vector<std::uint8_t> req(total, 0);
        req[0] = 72; // PutImage
        req[1] = 2;  // ZPixmap = 2
        write_le<std::uint16_t>(req.data() + 2, static_cast<std::uint16_t>(total / 4));
        write_le<std::uint32_t>(req.data() + 4, drawable);
        write_le<std::uint32_t>(req.data() + 8, gc);
        write_le<std::uint16_t>(req.data() + 12, static_cast<std::uint16_t>(width));
        write_le<std::uint16_t>(req.data() + 14, static_cast<std::uint16_t>(chunk_h));
        write_le<std::int16_t>(req.data() + 16, static_cast<std::int16_t>(dst_x));
        write_le<std::int16_t>(req.data() + 18, static_cast<std::int16_t>(dst_y + y));
        req[20] = 0; // left-pad = 0
        req[21] = root_depth_;
        std::memcpy(req.data() + 24, zpixmap_data.data() + static_cast<std::size_t>(y) * row_stride, chunk_bytes);

        if (send_request(req) == 0) return false;
    }
    return true;
}

std::expected<X11Geometry, std::string>
X11WireClient::get_geometry(std::uint32_t drawable) {
    std::array<std::uint8_t, 8> req{};
    req[0] = 14; // GetGeometry
    write_le<std::uint16_t>(req.data() + 2, 2);
    write_le<std::uint32_t>(req.data() + 4, drawable);

    const auto s = send_request(req);
    const auto rep = wait_for_reply(s);
    if (!rep) return std::unexpected(rep.error());

    X11Geometry g;
    g.x = read_le<std::int16_t>(rep->data() + 12);
    g.y = read_le<std::int16_t>(rep->data() + 14);
    g.width = read_le<std::uint16_t>(rep->data() + 16);
    g.height = read_le<std::uint16_t>(rep->data() + 18);
    return g;
}

std::expected<std::pair<int, int>, std::string>
X11WireClient::translate_coordinates(std::uint32_t src_win, std::uint32_t dst_win, int src_x, int src_y) {
    std::array<std::uint8_t, 16> req{};
    req[0] = 40; // TranslateCoordinates
    write_le<std::uint16_t>(req.data() + 2, 4);
    write_le<std::uint32_t>(req.data() + 4, src_win);
    write_le<std::uint32_t>(req.data() + 8, dst_win);
    write_le<std::int16_t>(req.data() + 12, static_cast<std::int16_t>(src_x));
    write_le<std::int16_t>(req.data() + 14, static_cast<std::int16_t>(src_y));

    const auto s = send_request(req);
    const auto rep = wait_for_reply(s);
    if (!rep) return std::unexpected(rep.error());

    const int dx = read_le<std::int16_t>(rep->data() + 12);
    const int dy = read_le<std::int16_t>(rep->data() + 14);
    return std::make_pair(dx, dy);
}

bool X11WireClient::reload_keyboard_mapping() {
    if (max_keycode_ < min_keycode_) return false;
    const std::uint8_t count = static_cast<std::uint8_t>(max_keycode_ - min_keycode_ + 1);

    std::array<std::uint8_t, 8> req{};
    req[0] = 101; // GetKeyboardMapping
    write_le<std::uint16_t>(req.data() + 2, 2);
    req[4] = min_keycode_;
    req[5] = count;

    const auto s1 = send_request(req);
    const auto rep1 = wait_for_reply(s1);
    if (!rep1) return false;

    keysyms_per_keycode_ = (*rep1)[1];
    const std::size_t n_syms = static_cast<std::size_t>(count) * keysyms_per_keycode_;
    keysym_table_.assign(n_syms, 0);
    if (32 + n_syms * 4 <= rep1->size()) {
        for (std::size_t i = 0; i < n_syms; ++i) {
            keysym_table_[i] = read_le<std::uint32_t>(rep1->data() + 32 + i * 4);
        }
    }

    // Also query GetModifierMapping (119) to discover exact dynamic NumLock bit (XK_Num_Lock = 0xFF7F)
    std::array<std::uint8_t, 4> mreq{119, 0, 1, 0};
    const auto s2 = send_request(mreq);
    const auto rep2 = wait_for_reply(s2);
    if (rep2 && rep2->size() >= 32) {
        const std::uint8_t kpm = (*rep2)[1];
        numlock_mask_ = kX11Mod2Mask; // Safe default
        if (kpm > 0 && 32 + static_cast<std::size_t>(8 * kpm) <= rep2->size()) {
            for (int mod = 0; mod < 8; ++mod) {
                for (int k = 0; k < kpm; ++k) {
                    const std::uint8_t kc = (*rep2)[32 + static_cast<std::size_t>(mod * kpm + k)];
                    if (kc != 0 && keycode_to_keysym(kc, 0) == 0xFF7Fu) {
                        numlock_mask_ = static_cast<std::uint16_t>(1u << mod);
                    }
                }
            }
        }
    }
    return true;
}

std::uint32_t X11WireClient::keycode_to_keysym(std::uint8_t keycode, std::uint16_t state) const noexcept {
    if (keycode < min_keycode_ || keycode > max_keycode_ || keysyms_per_keycode_ == 0) {
        return 0;
    }
    const std::size_t base = static_cast<std::size_t>(keycode - min_keycode_) * keysyms_per_keycode_;
    if (base >= keysym_table_.size()) return 0;

    const std::uint32_t ks0 = keysym_table_[base];
    const std::uint32_t ks1 = (keysyms_per_keycode_ >= 2 && base + 1 < keysym_table_.size())
                                  ? keysym_table_[base + 1]
                                  : 0;

    const bool shift = (state & kX11ShiftMask) != 0;
    const bool caps = (state & kX11LockMask) != 0;

    // CapsLock XORs with Shift ONLY for ASCII alphabetic keys 'a'..'z' / 'A'..'Z'!
    const bool is_alpha = (ks0 >= 'a' && ks0 <= 'z') || (ks0 >= 'A' && ks0 <= 'Z');
    if (is_alpha) {
        const bool upper = (shift != caps);
        if (upper) {
            if (ks1 != 0) return ks1;
            if (ks0 >= 'a' && ks0 <= 'z') return ks0 - 'a' + 'A';
            return ks0;
        }
        if (ks0 >= 'A' && ks0 <= 'Z') return ks0 - 'A' + 'a';
        return ks0;
    }

    // X11 Core Protocol §12.7: if second symbol is a Keypad KeySym (0xFF80..0xFFBD),
    // NumLock inverts Shift so Numpad 0..9 / '.' work naturally when NumLock is active.
    if (ks1 >= 0xFF80u && ks1 <= 0xFFBDu) {
        const bool numlock = (state & numlock_mask_) != 0;
        if (shift != numlock) {
            return ks1;
        }
        return (ks0 != 0) ? ks0 : ks1;
    }

    // Non-alphabetic keys: ignore CapsLock & NumLock for base ASCII symbol keys
    if (shift && ks1 != 0) {
        return ks1;
    }
    return ks0;
}

} // namespace flypy
