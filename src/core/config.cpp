#include "core/config.hpp"
#include "core/platform_nosudo.hpp"

#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <string_view>

namespace flypy {

namespace {

[[nodiscard]] std::string_view trim(std::string_view s) noexcept {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r' || s.front() == '\n')) {
        s.remove_prefix(1);
    }
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' || s.back() == '\n')) {
        s.remove_suffix(1);
    }
    return s;
}

[[nodiscard]] bool parse_bool(std::string_view v, bool fallback) noexcept {
    if (v == "1" || v == "true" || v == "TRUE" || v == "on" || v == "yes") return true;
    if (v == "0" || v == "false" || v == "FALSE" || v == "off" || v == "no") return false;
    return fallback;
}

} // namespace

ImeConfig ImeConfig::load_from_file(const std::string& path) {
    ImeConfig cfg;
    std::ifstream ifs(path);
    if (!ifs.is_open()) {
        return cfg;
    }

    std::string line;
    while (std::getline(ifs, line)) {
        std::string_view sv = trim(line);
        if (sv.empty() || sv.front() == '#' || sv.front() == ';') continue;
        if (sv.front() == '[' && sv.back() == ']') continue;
        const auto eq = sv.find('=');
        if (eq == std::string_view::npos) continue;

        const std::string_view key = trim(sv.substr(0, eq));
        const std::string_view val = trim(sv.substr(eq + 1));

        if (key == "page_size") {
            const long ps = std::strtol(std::string(val).c_str(), nullptr, 10);
            cfg.page_size = static_cast<std::size_t>(std::clamp<long>(ps, 3, 9));
        } else if (key == "default_chinese_mode") {
            cfg.default_chinese_mode = parse_bool(val, cfg.default_chinese_mode);
        } else if (key == "full_width_punctuation") {
            cfg.full_width_punctuation = parse_bool(val, cfg.full_width_punctuation);
        } else if (key == "enable_abbrev") {
            cfg.enable_abbrev = parse_bool(val, cfg.enable_abbrev);
        } else if (key == "pty_esc_switches_to_english") {
            cfg.pty_esc_switches_to_english = parse_bool(val, cfg.pty_esc_switches_to_english);
        } else if (key == "dark_theme") {
            cfg.dark_theme = parse_bool(val, cfg.dark_theme);
        } else if (key == "font_pixel_size") {
            const long fs = std::strtol(std::string(val).c_str(), nullptr, 10);
            cfg.font_pixel_size = static_cast<int>(std::clamp<long>(fs, 14, 36));
        } else if (key == "font_path") {
            cfg.custom_font_path = std::string(val);
        } else if (key == "sys_dict_path") {
            cfg.custom_sys_dict_path = std::string(val);
        }
    }
    return cfg;
}

bool ImeConfig::save_to_file(const std::string& path) const {
    if (auto slash = path.rfind('/'); slash != std::string::npos && slash > 0) {
        (void)ensure_dir_recursive(std::string_view(path).substr(0, slash));
    }
    std::ofstream ofs(path, std::ios::out | std::ios::trunc);
    if (!ofs.is_open()) return false;
    ofs << "# Flypy Xiaohe Shuangpin Configuration\n"
        << "page_size = " << page_size << "\n"
        << "default_chinese_mode = " << (default_chinese_mode ? "true" : "false") << "\n"
        << "full_width_punctuation = " << (full_width_punctuation ? "true" : "false") << "\n"
        << "enable_abbrev = " << (enable_abbrev ? "true" : "false") << "\n"
        << "pty_esc_switches_to_english = " << (pty_esc_switches_to_english ? "true" : "false") << "\n"
        << "dark_theme = " << (dark_theme ? "true" : "false") << "\n"
        << "font_pixel_size = " << font_pixel_size << "\n";
    if (!custom_font_path.empty()) {
        ofs << "font_path = " << custom_font_path << "\n";
    }
    if (!custom_sys_dict_path.empty()) {
        ofs << "sys_dict_path = " << custom_sys_dict_path << "\n";
    }
    return ofs.good();
}

} // namespace flypy
