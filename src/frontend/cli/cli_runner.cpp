#include "frontend/cli/cli_runner.hpp"
#include "core/decoder.hpp"
#include "core/ime_session.hpp"
#include "core/platform_nosudo.hpp"
#include "core/utf8.hpp"
#include "frontend/xim/x11_wire.hpp"

#include <cstdlib>
#include <optional>
#include <sstream>
#include <string>
#include <sys/utsname.h>
#include <unistd.h>

namespace flypy {

namespace {

std::string json_escape(std::string_view s) {
    std::string out;
    out.reserve(s.size() + 4);
    for (char c : s) {
        const auto uc = static_cast<std::uint8_t>(c);
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (uc < 0x20u) {
                    char hex[8];
                    std::snprintf(hex, sizeof(hex), "\\u%04x", uc);
                    out += hex;
                } else {
                    out.push_back(c);
                }
                break;
        }
    }
    return out;
}

bool parse_hex4(std::string_view s, std::size_t pos, std::uint16_t& out) noexcept {
    if (pos + 4 > s.size()) return false;
    std::uint16_t val = 0;
    for (std::size_t i = 0; i < 4; ++i) {
        const char c = s[pos + i];
        std::uint16_t nib = 0;
        if (c >= '0' && c <= '9') nib = static_cast<std::uint16_t>(c - '0');
        else if (c >= 'a' && c <= 'f') nib = static_cast<std::uint16_t>(10 + (c - 'a'));
        else if (c >= 'A' && c <= 'F') nib = static_cast<std::uint16_t>(10 + (c - 'A'));
        else return false;
        val = static_cast<std::uint16_t>((val << 4) | nib);
    }
    out = val;
    return true;
}

// Minimal zero-dependency JSON string field extractor for `flypy pipe`
// Ensures `"field"` is followed by `:` (so `"op":"keys","keys":"..."` never matches the value `"keys"`!)
std::string extract_json_string(std::string_view json, std::string_view field_name) {
    const std::string needle = "\"" + std::string(field_name) + "\"";
    std::size_t search_from = 0;
    while (search_from < json.size()) {
        auto pos = json.find(needle, search_from);
        if (pos == std::string_view::npos) return {};
        pos += needle.size();
        search_from = pos;
        while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\t')) {
            ++pos;
        }
        if (pos >= json.size() || json[pos] != ':') {
            continue; // That occurrence was a string value, not a JSON object key!
        }
        ++pos;
        while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\t')) {
            ++pos;
        }
        if (pos >= json.size() || json[pos] != '"') return {};
        ++pos;
        std::string val;
        while (pos < json.size() && json[pos] != '"') {
            if (json[pos] == '\\' && pos + 1 < json.size()) {
                ++pos;
                switch (json[pos]) {
                    case 'b': val.push_back('\b'); break;
                    case 'f': val.push_back('\f'); break;
                    case 'n': val.push_back('\n'); break;
                    case 'r': val.push_back('\r'); break;
                    case 't': val.push_back('\t'); break;
                    case '"': val.push_back('"'); break;
                    case '/': val.push_back('/'); break;
                    case '\\': val.push_back('\\'); break;
                    case 'u': {
                        std::uint16_t u1 = 0;
                        if (parse_hex4(json, pos + 1, u1)) {
                            pos += 4;
                            char32_t cp = u1;
                            if (u1 >= 0xD800u && u1 <= 0xDBFFu &&
                                pos + 6 < json.size() && json[pos + 1] == '\\' && json[pos + 2] == 'u') {
                                std::uint16_t u2 = 0;
                                if (parse_hex4(json, pos + 3, u2) && u2 >= 0xDC00u && u2 <= 0xDFFFu) {
                                    cp = 0x10000u +
                                         ((static_cast<char32_t>(u1 - 0xD800u) << 10) |
                                          static_cast<char32_t>(u2 - 0xDC00u));
                                    pos += 6;
                                }
                            }
                            val.append(utf8::encode_one(cp));
                        } else {
                            val.push_back('u');
                        }
                        break;
                    }
                    default: val.push_back(json[pos]); break;
                }
            } else {
                val.push_back(json[pos]);
            }
            ++pos;
        }
        return val;
    }
    return {};
}

std::optional<KeyEvent> parse_named_key(std::string_view k) {
    if (k == "Backspace" || k == "BS") return KeyEvent::special(KeyCode::Backspace);
    if (k == "Delete" || k == "Del") return KeyEvent::special(KeyCode::Delete);
    if (k == "Ctrl+Delete") return KeyEvent::special(KeyCode::Delete, kModCtrl);
    if (k == "Enter" || k == "Return") return KeyEvent::special(KeyCode::Enter);
    if (k == "Escape" || k == "Esc") return KeyEvent::special(KeyCode::Escape);
    if (k == "Tab") return KeyEvent::special(KeyCode::Tab);
    if (k == "Up") return KeyEvent::special(KeyCode::Up);
    if (k == "Down") return KeyEvent::special(KeyCode::Down);
    if (k == "Left") return KeyEvent::special(KeyCode::Left);
    if (k == "Right") return KeyEvent::special(KeyCode::Right);
    if (k == "Home") return KeyEvent::special(KeyCode::Home);
    if (k == "End") return KeyEvent::special(KeyCode::End);
    if (k == "PageUp" || k == "PgUp") return KeyEvent::special(KeyCode::PageUp);
    if (k == "PageDown" || k == "PgDn") return KeyEvent::special(KeyCode::PageDown);
    if (k == "Shift" || k == "ShiftTap") return KeyEvent::special(KeyCode::ShiftTap);
    if (k == "Ctrl+Space" || k == "Ctrl+\\" || k == "Toggle") return KeyEvent::special(KeyCode::ToggleMode);
    if (k == "Space") return KeyEvent::ascii(' ');
    if (k.size() == 6 && k.starts_with("Ctrl+") && k[5] >= '1' && k[5] <= '9') {
        return KeyEvent::ascii(k[5], kModCtrl);
    }
    if (k.size() == 1) {
        const auto uc = static_cast<std::uint8_t>(k[0]);
        if (uc >= 0x20u && uc <= 0x7Eu) {
            return KeyEvent::ascii(k[0]);
        }
    }
    return std::nullopt;
}

void feed_byte_sequence(ImeSession& session, std::string_view seq,
                        std::string& total_committed, bool& last_handled) {
    for (std::size_t i = 0; i < seq.size();) {
        const char c = seq[i];
        const auto uc = static_cast<std::uint8_t>(c);
        if (uc >= 0x20u && uc <= 0x7Eu) {
            const auto r = session.process_key(KeyEvent::ascii(c));
            last_handled = r.handled;
            if (!r.committed_text.empty()) {
                total_committed.append(r.committed_text);
            } else if (!r.handled) {
                total_committed.push_back(c);
            }
            ++i;
            continue;
        }
        std::optional<KeyEvent> sev;
        if (c == '\b' || uc == 0x7Fu) sev = KeyEvent::special(KeyCode::Backspace);
        else if (c == '\n' || c == '\r') sev = KeyEvent::special(KeyCode::Enter);
        else if (c == '\t') sev = KeyEvent::special(KeyCode::Tab);
        else if (c == '\x1b') sev = KeyEvent::special(KeyCode::Escape);
        else if (c == '\0' || c == '\x1c') sev = KeyEvent::special(KeyCode::ToggleMode);

        if (sev.has_value()) {
            const auto r = session.process_key(*sev);
            last_handled = r.handled;
            if (!r.committed_text.empty()) {
                total_committed.append(r.committed_text);
            } else if (!r.handled) {
                total_committed.push_back(c);
            }
            ++i;
            continue;
        }

        // Non-ASCII UTF-8 or other control bytes: flush/reset active composition and pass through intact
        if (session.state() == SessionState::Composing || session.state() == SessionState::TempEnglish) {
            const auto pv = session.current_preedit_view();
            total_committed.append(pv.selected_prefix);
            for (char rc : pv.segmented_code) {
                if (rc != '\'') total_committed.push_back(rc);
            }
            session.reset_composition();
        }
        last_handled = false;
        total_committed.push_back(c);
        ++i;
    }
}

void write_session_json(std::ostream& out, const ImeSession& session,
                        bool handled, std::string_view committed) {
    const PreeditView view = session.current_preedit_view();
    out << "{\"ok\":true"
        << ",\"handled\":" << (handled ? "true" : "false")
        << ",\"mode\":\"" << (view.chinese_mode ? (view.temp_english ? "temp_en" : "zh") : "en") << "\""
        << ",\"committed\":\"" << json_escape(committed) << "\""
        << ",\"preedit\":\"" << json_escape(view.selected_prefix + view.segmented_code) << "\""
        << ",\"page\":" << (view.total_pages > 0 ? (view.page_index + 1) : 0)
        << ",\"total_pages\":" << view.total_pages
        << ",\"candidates\":[";
    for (std::size_t i = 0; i < view.page_candidates.size(); ++i) {
        if (i > 0) out << ',';
        out << "\"" << json_escape(view.page_candidates[i].text) << "\"";
    }
    out << "]}\n";
    out.flush();
}

} // namespace

int CliRunner::run_repl(const SystemDictionary& sys_dict,
                        UserDictionary& user_dict,
                        const ImeConfig& config,
                        std::istream& in,
                        std::ostream& out) {
    ImeSession session(sys_dict, &user_dict, config);

    out << "Flypy C++23 Xiaohe Shuangpin Interactive REPL\n"
        << "  Type shuangpin lines (e.g. 'xnheulpb ', 'pcdekk ', 'xhup ') to simulate keystrokes,\n"
        << "  or ':q <text>' to query encodings, ':toggle' to switch zh/en, ':quit' to exit.\n";

    std::string line;
    while (true) {
        out << (session.is_chinese_mode() ? "[鹤|中]> " : "[鹤|英]> ") << std::flush;
        if (!std::getline(in, line)) break;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line == ":quit" || line == ":exit") break;
        if (line == ":toggle") {
            (void)session.process_key(KeyEvent::special(KeyCode::ToggleMode));
            continue;
        }
        if (line == ":reset") {
            session.reset_composition();
            continue;
        }
        if (line.starts_with(":q ")) {
            (void)run_query(sys_dict, &user_dict, std::string_view(line).substr(3), out);
            continue;
        }

        std::string total_committed;
        bool last_handled = false;
        feed_byte_sequence(session, line, total_committed, last_handled);
        if (!total_committed.empty()) {
            out << "  Committed: " << total_committed << "\n";
        }
        const PreeditView pv = session.current_preedit_view();
        if (pv.visible) {
            out << "  Preedit:   " << pv.selected_prefix << pv.segmented_code << "\n  Candidates:";
            for (const auto& c : pv.page_candidates) {
                out << ' ' << c.label_index << '.' << c.text << (c.highlighted ? "*" : "");
            }
            if (pv.total_pages > 1) {
                out << " [" << (pv.page_index + 1) << "/" << pv.total_pages << "]";
            }
            out << "\n";
        }
    }

    (void)user_dict.flush();
    return 0;
}

int CliRunner::run_pipe(const SystemDictionary& sys_dict,
                        UserDictionary& user_dict,
                        const ImeConfig& config,
                        std::istream& in,
                        std::ostream& out) {
    ImeSession session(sys_dict, &user_dict, config);
    BigramBeamDecoder decoder(sys_dict, &user_dict);

    DecodeContext pipe_dctx;
    pipe_dctx.enable_abbrev = config.enable_abbrev;

    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        std::string_view trimmed(line);
        while (!trimmed.empty() && (trimmed.front() == ' ' || trimmed.front() == '\t')) {
            trimmed.remove_prefix(1);
        }
        if (trimmed.empty()) continue;

        // Support both JSON commands `{"op":...}` and simple plain-text shuangpin code lines
        if (trimmed.front() != '{') {
            const auto cands = decoder.decode(trimmed, pipe_dctx);
            out << "{\"ok\":true,\"code\":\"" << json_escape(trimmed) << "\",\"candidates\":[";
            const std::size_t n = std::min<std::size_t>(cands.size(), 10);
            for (std::size_t i = 0; i < n; ++i) {
                if (i > 0) out << ',';
                out << "\"" << json_escape(cands[i].text) << "\"";
            }
            out << "]}\n";
            out.flush();
            continue;
        }

        const std::string op = extract_json_string(trimmed, "op");
        if (op == "quit") {
            out << "{\"ok\":true,\"bye\":true}\n";
            out.flush();
            break;
        }
        if (op == "reset") {
            session.reset_composition();
            write_session_json(out, session, true, {});
            continue;
        }
        if (op == "toggle") {
            const auto r = session.process_key(KeyEvent::special(KeyCode::ToggleMode));
            write_session_json(out, session, r.handled, r.committed_text);
            continue;
        }
        if (op == "key") {
            const std::string k = extract_json_string(trimmed, "key");
            const auto kev = parse_named_key(k);
            if (!kev.has_value()) {
                out << "{\"ok\":false,\"error\":\"unknown key\"}\n";
                out.flush();
                continue;
            }
            const auto r = session.process_key(*kev);
            write_session_json(out, session, r.handled, r.committed_text);
            continue;
        }
        if (op == "keys") {
            const std::string ks = extract_json_string(trimmed, "keys");
            std::string committed;
            bool last_handled = false;
            feed_byte_sequence(session, ks, committed, last_handled);
            write_session_json(out, session, last_handled, committed);
            continue;
        }
        if (op == "decode") {
            const std::string code = extract_json_string(trimmed, "code");
            const auto cands = decoder.decode(code, pipe_dctx);
            out << "{\"ok\":true,\"code\":\"" << json_escape(code) << "\",\"candidates\":[";
            const std::size_t n = std::min<std::size_t>(cands.size(), 15);
            for (std::size_t i = 0; i < n; ++i) {
                if (i > 0) out << ',';
                out << "\"" << json_escape(cands[i].text) << "\"";
            }
            out << "]}\n";
            out.flush();
            continue;
        }
        if (op == "query") {
            const std::string text = extract_json_string(trimmed, "text");
            const auto exp = decoder.explain_query(text);
            out << "{\"ok\":true,\"input\":\"" << json_escape(exp.input) << "\""
                << ",\"pinyin\":\"" << json_escape(exp.summary_pinyin) << "\""
                << ",\"flypy\":\"" << json_escape(exp.summary_flypy) << "\""
                << ",\"abbrev\":\"" << json_escape(exp.summary_abbrev) << "\""
                << ",\"mnemonic\":\"" << json_escape(exp.summary_mnemonic) << "\"}\n";
            out.flush();
            continue;
        }

        out << "{\"ok\":false,\"error\":\"unknown op\"}\n";
        out.flush();
    }

    (void)user_dict.flush();
    return 0;
}

int CliRunner::run_query(const SystemDictionary& sys_dict,
                         const UserDictionary* user_dict,
                         std::string_view query_arg,
                         std::ostream& out) {
    if (query_arg.empty()) {
        out << "Usage: flypy query <汉字词句 | 全拼 | 双拼编码>\n";
        return 1;
    }

    BigramBeamDecoder decoder(sys_dict, user_dict);
    const QueryExplanation exp = decoder.explain_query(query_arg);

    out << "查询输入: " << exp.input << "\n";
    if (!exp.summary_pinyin.empty()) {
        out << "标准全拼: " << exp.summary_pinyin << "\n";
    }
    if (!exp.summary_flypy.empty()) {
        out << "小鹤双拼: " << exp.summary_flypy;
        std::string continuous;
        for (char c : exp.summary_flypy) {
            if (c != '\'') continuous.push_back(c);
        }
        if (continuous != exp.summary_flypy) {
            out << "  (连打: " << continuous << ")";
        }
        out << "\n";
    }
    if (!exp.summary_mnemonic.empty()) {
        out << "键位口诀: " << exp.summary_mnemonic << "\n";
    }
    if (exp.summary_abbrev.size() >= 2) {
        out << "声母简拼: " << exp.summary_abbrev << "\n";
    }

    if (!exp.char_breakdown.empty()) {
        out << "逐字拆解:\n";
        for (const auto& ci : exp.char_breakdown) {
            out << "  " << ci.character;
            if (!ci.primary_pinyin.empty()) {
                out << " -> " << ci.primary_pinyin << " -> [" << ci.primary_flypy << "]";
                if (ci.all_readings.size() > 1) {
                    out << "  (多音:";
                    for (const auto& [py, fk] : ci.all_readings) {
                        out << ' ' << py << '=' << fk;
                    }
                    out << ')';
                }
            }
            out << "\n";
        }
    }

    if (!exp.decoded_candidates.empty()) {
        out << "解码候选:";
        const std::size_t n = std::min<std::size_t>(exp.decoded_candidates.size(), 10);
        for (std::size_t i = 0; i < n; ++i) {
            out << ' ' << (i + 1) << '.' << exp.decoded_candidates[i].text;
        }
        out << "\n";
    }
    return 0;
}

int CliRunner::run_doctor(const SystemDictionary& sys_dict,
                          const UserDictionary& user_dict,
                          FontEngine& font_engine,
                          const ImeConfig& config,
                          std::ostream& out) {
    struct utsname uts{};
    (void)::uname(&uts);

    const std::string home = get_home_dir();
    const std::string cfg_dir = get_xdg_config_dir();
    const std::string data_dir = get_xdg_data_dir();
    const bool cfg_ok = ensure_dir_recursive(cfg_dir) && (::access(cfg_dir.c_str(), W_OK | X_OK) == 0);
    const bool data_ok = ensure_dir_recursive(data_dir) && (::access(data_dir.c_str(), W_OK | X_OK) == 0);

    out << "=== Flypy Xiaohe Shuangpin Environment Doctor ===\n";
    out << "[System]   OS: " << uts.sysname << " " << uts.release << " (" << uts.machine << ")\n";
    out << "[Account]  UID: " << ::getuid() << " (No-sudo userspace mode)\n";
    out << "[Paths]    HOME:       " << home << "\n";
    out << "           Config dir: " << cfg_dir << (cfg_ok ? " [writable]" : " [ERROR: not writable]") << "\n";
    out << "           Data dir:   " << data_dir << (data_ok ? " [writable]" : " [ERROR: not writable]") << "\n";
    out << "[Dict]     System lexicon entries: " << sys_dict.word_count()
        << " (unique vocab: " << sys_dict.vocab_count() << ")\n";
    out << "           User learned entries:   " << user_dict.size() << " (" << user_dict.path() << ")\n";

    (void)font_engine.auto_discover_truetype(config.custom_font_path);
    out << "[Font]     Embedded 16x16 Regular pack: " << (font_engine.has_fallback() ? "READY" : "MISSING") << "\n";
    if (font_engine.has_truetype()) {
        out << "           Vector TrueType (.ttf/.ttc): " << font_engine.loaded_truetype_path() << "\n";
    } else {
        out << "           Vector TrueType (.ttf/.ttc): None found (using embedded 9,800-glyph Regular bitmap pack)\n";
    }

    const char* disp_env = std::getenv("DISPLAY");
    if (disp_env != nullptr && disp_env[0] != '\0') {
        const auto pdisp = parse_x11_display(disp_env);
        out << "[X11/XIM]  DISPLAY=" << disp_env;
        if (pdisp.has_value()) {
            const auto cookie = find_xauthority_cookie(*pdisp);
            out << " (" << (pdisp->use_unix_socket ? "UNIX socket" : "TCP")
                << ", Xauthority cookie: " << (cookie.has_value() ? cookie->name : "none") << ")\n";
        } else {
            out << " (parse warning: " << pdisp.error() << ")\n";
        }
    } else {
        out << "[X11/XIM]  DISPLAY is unset (headless SSH session -> use `flypy shell`)\n";
    }

    out << "\n--- Quick Start (No sudo required) ---\n"
        << "1. Pure SSH / Terminal:\n"
        << "     flypy shell\n"
        << "2. CentOS 7 X11 Desktop / VNC / ssh -X:\n"
        << "     flypy xim &\n"
        << "     export XMODIFIERS=\"@im=flypy\" GTK_IM_MODULE=xim QT_IM_MODULE=xim\n";
    return (sys_dict.is_loaded() && font_engine.has_fallback() && cfg_ok && data_ok) ? 0 : 1;
}

} // namespace flypy
