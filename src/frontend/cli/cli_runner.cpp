#include "frontend/cli/cli_runner.hpp"
#include "core/decoder.hpp"
#include "core/ime_session.hpp"
#include "core/platform_nosudo.hpp"
#include "frontend/xim/x11_wire.hpp"

#include <cstdlib>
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
                    case 'n': val.push_back('\n'); break;
                    case 'r': val.push_back('\r'); break;
                    case 't': val.push_back('\t'); break;
                    case '"': val.push_back('"'); break;
                    case '\\': val.push_back('\\'); break;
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

KeyEvent parse_named_key(std::string_view k) {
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
    if (k == "PageUp" || k == "PgUp") return KeyEvent::special(KeyCode::PageUp);
    if (k == "PageDown" || k == "PgDn") return KeyEvent::special(KeyCode::PageDown);
    if (k == "Shift" || k == "ShiftTap") return KeyEvent::special(KeyCode::ShiftTap);
    if (k == "Ctrl+Space" || k == "Toggle") return KeyEvent::special(KeyCode::ToggleMode);
    if (k == "Space") return KeyEvent::ascii(' ');
    if (k.size() == 1) return KeyEvent::ascii(k[0]);
    return KeyEvent::special(KeyCode::Escape);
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
    BigramBeamDecoder decoder(sys_dict, &user_dict);

    out << "Flypy C++23 Xiaohe Shuangpin Interactive REPL\n"
        << "  Type shuangpin lines (e.g. 'xnheulpb ', 'pcdekk ', 'xhup ') to simulate keystrokes,\n"
        << "  or ':q <text>' to query encodings, ':toggle' to switch zh/en, ':quit' to exit.\n";

    std::string line;
    while (true) {
        out << (session.is_chinese_mode() ? "[鹤|中]> " : "[鹤|英]> ") << std::flush;
        if (!std::getline(in, line)) break;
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
        for (char c : line) {
            const ProcessResult r = session.process_key(KeyEvent::ascii(c));
            if (!r.committed_text.empty()) {
                total_committed.append(r.committed_text);
            } else if (!r.handled) {
                total_committed.push_back(c);
            }
        }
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

    std::string line;
    while (std::getline(in, line)) {
        if (line.empty()) continue;

        // Support both JSON commands `{"op":...}` and simple plain-text shuangpin code lines
        if (line.front() != '{') {
            const auto cands = decoder.decode(line);
            out << "{\"ok\":true,\"code\":\"" << json_escape(line) << "\",\"candidates\":[";
            const std::size_t n = std::min<std::size_t>(cands.size(), 10);
            for (std::size_t i = 0; i < n; ++i) {
                if (i > 0) out << ',';
                out << "\"" << json_escape(cands[i].text) << "\"";
            }
            out << "]}\n";
            out.flush();
            continue;
        }

        const std::string op = extract_json_string(line, "op");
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
            const std::string k = extract_json_string(line, "key");
            const auto r = session.process_key(parse_named_key(k));
            write_session_json(out, session, r.handled, r.committed_text);
            continue;
        }
        if (op == "keys") {
            const std::string ks = extract_json_string(line, "keys");
            std::string committed;
            bool last_handled = false;
            for (char c : ks) {
                const auto r = session.process_key(KeyEvent::ascii(c));
                last_handled = r.handled;
                if (!r.committed_text.empty()) {
                    committed.append(r.committed_text);
                } else if (!r.handled) {
                    committed.push_back(c);
                }
            }
            write_session_json(out, session, last_handled, committed);
            continue;
        }
        if (op == "decode") {
            const std::string code = extract_json_string(line, "code");
            const auto cands = decoder.decode(code);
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
            const std::string text = extract_json_string(line, "text");
            const auto exp = decoder.explain_query(text);
            out << "{\"ok\":true,\"input\":\"" << json_escape(exp.input) << "\""
                << ",\"pinyin\":\"" << json_escape(exp.summary_pinyin) << "\""
                << ",\"flypy\":\"" << json_escape(exp.summary_flypy) << "\""
                << ",\"abbrev\":\"" << json_escape(exp.summary_abbrev) << "\"}\n";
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
    const bool cfg_ok = ensure_dir_recursive(cfg_dir);
    const bool data_ok = ensure_dir_recursive(data_dir);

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
    return (sys_dict.is_loaded() && font_engine.has_fallback() && data_ok) ? 0 : 1;
}

} // namespace flypy
