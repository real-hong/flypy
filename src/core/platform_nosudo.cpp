#include "core/platform_nosudo.hpp"

#include <arpa/inet.h>
#include <array>
#include <cerrno>
#include <cstdlib>
#include <ctime>
#include <fstream>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <unistd.h>

namespace flypy {

namespace {

consteval std::array<std::uint32_t, 256> make_crc32_table() noexcept {
    std::array<std::uint32_t, 256> table{};
    for (std::uint32_t i = 0; i < 256; ++i) {
        std::uint32_t c = i;
        for (int k = 0; k < 8; ++k) {
            c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
        }
        table[i] = c;
    }
    return table;
}

inline constexpr auto kCrc32Table = make_crc32_table();

[[nodiscard]] std::string_view trim_ws(std::string_view sv) noexcept {
    while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t' || sv.front() == '\r' || sv.front() == '\n')) {
        sv.remove_prefix(1);
    }
    while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t' || sv.back() == '\r' || sv.back() == '\n')) {
        sv.remove_suffix(1);
    }
    return sv;
}

[[nodiscard]] bool iequals_ascii(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.size(); ++i) {
        char ca = a[i];
        char cb = b[i];
        if (ca >= 'A' && ca <= 'Z') ca = static_cast<char>(ca - 'A' + 'a');
        if (cb >= 'A' && cb <= 'Z') cb = static_cast<char>(cb - 'A' + 'a');
        if (ca != cb) return false;
    }
    return true;
}

} // namespace

std::uint32_t compute_crc32(std::span<const std::byte> data) noexcept {
    std::uint32_t crc = 0xFFFFFFFFu;
    for (std::byte b : data) {
        const auto idx = static_cast<std::uint8_t>((crc ^ static_cast<std::uint8_t>(b)) & 0xFFu);
        crc = kCrc32Table[idx] ^ (crc >> 8);
    }
    return crc ^ 0xFFFFFFFFu;
}

std::int64_t monotonic_ms() noexcept {
    struct timespec ts{};
    if (::clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0;
    }
    return static_cast<std::int64_t>(ts.tv_sec) * 1000LL + static_cast<std::int64_t>(ts.tv_nsec) / 1000000LL;
}

std::string get_home_dir() {
    if (const char* env_home = std::getenv("HOME"); env_home != nullptr && env_home[0] == '/') {
        return std::string(env_home);
    }
    // Pure /etc/passwd scan matching getuid() — avoids static glibc getpwuid -> NSS dlopen crash!
    const std::string target_uid = std::to_string(static_cast<unsigned long>(::getuid()));
    std::ifstream ifs("/etc/passwd");
    std::string line;
    while (std::getline(ifs, line)) {
        if (line.empty() || line[0] == '#') continue;
        // Format: name:passwd:uid:gid:gecos:dir:shell
        std::array<std::string_view, 7> fields{};
        std::string_view rem(line);
        std::size_t count = 0;
        while (count < 7) {
            auto pos = rem.find(':');
            if (pos == std::string_view::npos) {
                fields[count++] = rem;
                break;
            }
            fields[count++] = rem.substr(0, pos);
            rem.remove_prefix(pos + 1);
        }
        if (count >= 6 && fields[2] == target_uid && !fields[5].empty() && fields[5].front() == '/') {
            return std::string(fields[5]);
        }
    }
    // UID-namespaced fallback for LDAP/SSSD accounts invoked with HOME unset so multi-user nodes never collide
    return "/tmp/flypy-uid-" + target_uid;
}

std::string get_xdg_config_dir() {
    if (const char* xdg = std::getenv("XDG_CONFIG_HOME"); xdg != nullptr && xdg[0] == '/') {
        return std::string(xdg) + "/flypy";
    }
    return get_home_dir() + "/.config/flypy";
}

std::string get_xdg_data_dir() {
    if (const char* xdg = std::getenv("XDG_DATA_HOME"); xdg != nullptr && xdg[0] == '/') {
        return std::string(xdg) + "/flypy";
    }
    return get_home_dir() + "/.local/share/flypy";
}

bool ensure_dir_recursive(std::string_view path) {
    if (path.empty()) return false;
    std::string cur;
    cur.reserve(path.size() + 1);
    if (path.front() == '/') {
        cur.push_back('/');
    }
    std::size_t pos = (path.front() == '/') ? 1 : 0;
    while (pos <= path.size()) {
        auto slash = path.find('/', pos);
        std::string_view part = (slash == std::string_view::npos)
                                    ? path.substr(pos)
                                    : path.substr(pos, slash - pos);
        if (!part.empty()) {
            if (!cur.empty() && cur.back() != '/') {
                cur.push_back('/');
            }
            cur.append(part);
            if (::mkdir(cur.c_str(), 0700) != 0) {
                struct stat st{};
                if (::stat(cur.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) {
                    return false;
                }
            }
        }
        if (slash == std::string_view::npos) break;
        pos = slash + 1;
    }
    return true;
}

std::expected<std::vector<ResolvedEndpoint>, std::string>
resolve_host_nosudo(std::string_view host) {
    host = trim_ws(host);
    if (host.size() >= 2 && host.front() == '[' && host.back() == ']') {
        host.remove_prefix(1);
        host.remove_suffix(1);
    }

    std::vector<ResolvedEndpoint> out;
    if (host.empty() || iequals_ascii(host, "localhost") || iequals_ascii(host, "ip6-localhost")) {
        ResolvedEndpoint v4{};
        v4.is_ipv6 = false;
        v4.addr_bytes[0] = 127;
        v4.addr_bytes[1] = 0;
        v4.addr_bytes[2] = 0;
        v4.addr_bytes[3] = 1;
        out.push_back(v4);

        ResolvedEndpoint v6{};
        v6.is_ipv6 = true;
        v6.addr_bytes[15] = 1;
        out.push_back(v6);
        return out;
    }

    std::string host_str(host);
    ResolvedEndpoint ep{};
    if (::inet_pton(AF_INET, host_str.c_str(), ep.addr_bytes) == 1) {
        ep.is_ipv6 = false;
        out.push_back(ep);
        return out;
    }
    if (::inet_pton(AF_INET6, host_str.c_str(), ep.addr_bytes) == 1) {
        ep.is_ipv6 = true;
        out.push_back(ep);
        return out;
    }

    // Parse /etc/hosts directly without NSS dlopen
    std::ifstream ifs("/etc/hosts");
    std::string line;
    while (std::getline(ifs, line)) {
        std::string_view sv(line);
        if (auto hash = sv.find('#'); hash != std::string_view::npos) {
            sv = sv.substr(0, hash);
        }
        sv = trim_ws(sv);
        if (sv.empty()) continue;

        std::size_t sp = 0;
        while (sp < sv.size() && sv[sp] != ' ' && sv[sp] != '\t') ++sp;
        std::string ip_token(sv.substr(0, sp));
        std::string_view names = trim_ws(sv.substr(sp));

        bool matched = false;
        while (!names.empty()) {
            std::size_t nsp = 0;
            while (nsp < names.size() && names[nsp] != ' ' && names[nsp] != '\t') ++nsp;
            if (iequals_ascii(names.substr(0, nsp), host)) {
                matched = true;
                break;
            }
            names = trim_ws(names.substr(nsp));
        }
        if (!matched) continue;

        ResolvedEndpoint cand{};
        if (::inet_pton(AF_INET, ip_token.c_str(), cand.addr_bytes) == 1) {
            cand.is_ipv6 = false;
            out.push_back(cand);
        } else if (::inet_pton(AF_INET6, ip_token.c_str(), cand.addr_bytes) == 1) {
            cand.is_ipv6 = true;
            out.push_back(cand);
        }
    }

    if (out.empty()) {
        return std::unexpected("Unable to resolve host without NSS: " + host_str);
    }
    return out;
}

std::string get_local_nodename() {
    struct utsname uts{};
    if (::uname(&uts) == 0 && uts.nodename[0] != '\0') {
        return std::string(uts.nodename);
    }
    return "localhost";
}

} // namespace flypy
