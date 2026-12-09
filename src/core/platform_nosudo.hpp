#pragma once

#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

namespace flypy {

// Alignment-safe & UBSan-clean little-endian / big-endian binary readers & writers
template <typename T>
    requires std::is_trivially_copyable_v<T>
[[nodiscard]] inline T read_le(const void* ptr) noexcept {
    T val{};
    std::memcpy(&val, ptr, sizeof(T));
    if constexpr (std::endian::native == std::endian::big && sizeof(T) > 1 && std::is_integral_v<T>) {
        val = std::byteswap(val);
    }
    return val;
}

template <typename T>
    requires std::is_trivially_copyable_v<T>
[[nodiscard]] inline T read_be(const void* ptr) noexcept {
    T val{};
    std::memcpy(&val, ptr, sizeof(T));
    if constexpr (std::endian::native == std::endian::little && sizeof(T) > 1 && std::is_integral_v<T>) {
        val = std::byteswap(val);
    }
    return val;
}

template <typename T>
    requires std::is_trivially_copyable_v<T>
inline void write_le(void* ptr, T val) noexcept {
    if constexpr (std::endian::native == std::endian::big && sizeof(T) > 1 && std::is_integral_v<T>) {
        val = std::byteswap(val);
    }
    std::memcpy(ptr, &val, sizeof(T));
}

template <typename T>
    requires std::is_trivially_copyable_v<T>
inline void write_be(void* ptr, T val) noexcept {
    if constexpr (std::endian::native == std::endian::little && sizeof(T) > 1 && std::is_integral_v<T>) {
        val = std::byteswap(val);
    }
    std::memcpy(ptr, &val, sizeof(T));
}

// IEEE 802.3 CRC32 (constexpr table, zero external zlib dependency)
[[nodiscard]] std::uint32_t compute_crc32(std::span<const std::byte> data) noexcept;

// Monotonic clock in milliseconds (Linux 2.6+ clock_gettime(CLOCK_MONOTONIC))
[[nodiscard]] std::int64_t monotonic_ms() noexcept;

// NSS-free user home & XDG directory discovery (never calls getpwuid / dlopen)
[[nodiscard]] std::string get_home_dir();
[[nodiscard]] std::string get_xdg_config_dir();
[[nodiscard]] std::string get_xdg_data_dir();
[[nodiscard]] bool ensure_dir_recursive(std::string_view path);

// NSS-free hostname lookup for TCP X11 connections (never calls getaddrinfo / gethostbyname)
struct ResolvedEndpoint {
    bool is_ipv6 = false;
    std::uint8_t addr_bytes[16]{}; // 4 bytes for IPv4, 16 bytes for IPv6 (network byte order)
};

[[nodiscard]] std::expected<std::vector<ResolvedEndpoint>, std::string>
resolve_host_nosudo(std::string_view host);

// Local machine nodename via uname() (used for .Xauthority FamilyLocal matching)
[[nodiscard]] std::string get_local_nodename();

} // namespace flypy
