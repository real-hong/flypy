#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace flypy {

struct ImeConfig {
    std::size_t page_size = 5;            // Candidates per page (5..9)
    bool default_chinese_mode = true;     // Start in Chinese mode
    bool full_width_punctuation = true;   // Smart Chinese punctuation in Chinese mode
    bool enable_abbrev = true;            // Enable whole-word initial abbreviation (e.g. xhup)
    bool pty_esc_switches_to_english = false; // Optional Vim helper in PTY mode
    bool dark_theme = true;               // Candidate window color theme
    int font_pixel_size = 18;             // TrueType target pixel height (14..36)
    std::string custom_font_path;         // Optional explicit .ttf/.ttc path
    std::string custom_sys_dict_path;     // Optional external sys.dict override

    [[nodiscard]] static ImeConfig load_from_file(const std::string& path);
    [[nodiscard]] bool save_to_file(const std::string& path) const;
};

} // namespace flypy
