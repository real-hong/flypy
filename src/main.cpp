#include "core/config.hpp"
#include "core/dictionary.hpp"
#include "core/platform_nosudo.hpp"
#include "embedded_resources.hpp"
#include "frontend/cli/cli_runner.hpp"
#include "frontend/pty/pty_shell.hpp"
#include "frontend/xim/xim_server.hpp"
#include "ui/font_engine.hpp"

#include <atomic>
#include <csignal>
#include <cstdlib>
#include <iostream>
#include <string>
#include <string_view>
#include <vector>

namespace {

std::atomic<bool> g_stop_requested{false};

void on_termination_signal(int) noexcept {
    g_stop_requested.store(true);
}

void print_help(std::ostream& os) {
    os << "Flypy - Zero-Dependency C++23 Xiaohe Shuangpin (小鹤双拼) Input Method\n"
       << "Compatible with CentOS 7 (Linux 3.10 / glibc 2.17) without sudo privileges.\n\n"
       << "Usage:\n"
       << "  flypy shell [--no-status-bar] [--esc-english] [-- <cmd> [args...]]\n"
       << "      Start transparent SSH/terminal PTY wrapper (toggle zh/en: Ctrl+Space or Ctrl+\\)\n\n"
       << "  flypy xim [--display <DISPLAY>] [--name <im_name>] [--font <ttf_path>] [--light|--dark]\n"
       << "      Start X11 XIM desktop server with floating candidate popup\n"
       << "      Client env: XMODIFIERS=@im=flypy GTK_IM_MODULE=xim QT_IM_MODULE=xim\n\n"
       << "  flypy query <汉字词句 | 全拼 | 双拼编码>\n"
       << "      Query Xiaohe Shuangpin codes, Pinyin readings, or candidate words\n\n"
       << "  flypy repl\n"
       << "      Interactive CLI test bench\n\n"
       << "  flypy pipe\n"
       << "      Line-oriented JSON-Lines IPC engine over stdin/stdout\n\n"
       << "  flypy doctor\n"
       << "      Run environment, font, Xauthority, and user-directory diagnostics\n";
}

} // namespace

int main(int argc, char** argv) {
    using namespace flypy;

    std::vector<std::string_view> args;
    for (int i = 1; i < argc; ++i) {
        args.emplace_back(argv[i]);
    }

    if (args.empty() || args[0] == "-h" || args[0] == "--help" || args[0] == "help") {
        print_help(std::cout);
        return 0;
    }
    if (args[0] == "-v" || args[0] == "--version" || args[0] == "version") {
        std::cout << "flypy 1.0.0 (C++23, Xiaohe Shuangpin, Zero-Dependency)\n";
        return 0;
    }

    const std::string cfg_path = get_xdg_config_dir() + "/config.ini";
    ImeConfig config = ImeConfig::load_from_file(cfg_path);

    SystemDictionary sys_dict;
    bool dict_loaded = false;
    if (!config.custom_sys_dict_path.empty()) {
        if (auto r = sys_dict.load_from_file(config.custom_sys_dict_path); r.has_value()) {
            dict_loaded = true;
        }
    }
    if (!dict_loaded) {
        const std::string user_override_dict = get_xdg_data_dir() + "/sys.dict";
        if (auto r = sys_dict.load_from_file(user_override_dict); r.has_value()) {
            dict_loaded = true;
        }
    }
    if (!dict_loaded) {
        auto r = sys_dict.load_from_memory(embedded::system_dictionary_bytes(), /*verify_crc=*/false);
        if (!r) {
            std::cerr << "Fatal: Failed to load embedded system dictionary: " << r.error() << "\n";
            return 1;
        }
    }

    UserDictionary user_dict;
    const std::string user_dict_path = get_xdg_data_dir() + "/user_dict.tsv";
    (void)user_dict.load(user_dict_path);

    FontEngine font_engine;
    if (!font_engine.load_embedded_fallback(embedded::fallback_font_16_bytes())) {
        std::cerr << "Fatal: Failed to load embedded 16x16 fallback font\n";
        return 1;
    }

    const std::string_view subcmd = args[0];

    if (subcmd == "query") {
        if (args.size() < 2) {
            std::cerr << "Usage: flypy query <汉字词句 | 全拼 | 双拼编码>\n";
            return 1;
        }
        std::string joined;
        for (std::size_t i = 1; i < args.size(); ++i) {
            if (i > 1) joined.push_back(' ');
            joined.append(args[i]);
        }
        return CliRunner::run_query(sys_dict, &user_dict, joined, std::cout);
    }

    if (subcmd == "doctor") {
        return CliRunner::run_doctor(sys_dict, user_dict, font_engine, config, std::cout);
    }

    if (subcmd == "repl") {
        return CliRunner::run_repl(sys_dict, user_dict, config);
    }

    if (subcmd == "pipe") {
        return CliRunner::run_pipe(sys_dict, user_dict, config);
    }

    if (subcmd == "shell") {
        PtyShellOptions popts;
        for (std::size_t i = 1; i < args.size(); ++i) {
            if (args[i] == "--") {
                for (std::size_t k = i + 1; k < args.size(); ++k) {
                    popts.command_argv.emplace_back(args[k]);
                }
                break;
            }
            if (args[i] == "--no-status-bar" || args[i] == "--inline") {
                popts.reserve_status_row = false;
            } else if (args[i] == "--esc-english") {
                config.pty_esc_switches_to_english = true;
            } else {
                for (std::size_t k = i; k < args.size(); ++k) {
                    popts.command_argv.emplace_back(args[k]);
                }
                break;
            }
        }
        PtyShell shell(sys_dict, user_dict, config);
        return shell.run(popts);
    }

    if (subcmd == "xim") {
        std::string display_arg;
        std::string im_name = "flypy";
        for (std::size_t i = 1; i < args.size(); ++i) {
            if (args[i] == "--display" && i + 1 < args.size()) {
                display_arg = std::string(args[++i]);
            } else if (args[i] == "--name" && i + 1 < args.size()) {
                im_name = std::string(args[++i]);
            } else if (args[i] == "--font" && i + 1 < args.size()) {
                config.custom_font_path = std::string(args[++i]);
            } else if (args[i] == "--light") {
                config.dark_theme = false;
            } else if (args[i] == "--dark") {
                config.dark_theme = true;
            }
        }

        (void)font_engine.auto_discover_truetype(config.custom_font_path);

        std::signal(SIGINT, on_termination_signal);
        std::signal(SIGTERM, on_termination_signal);
        std::signal(SIGHUP, on_termination_signal);
        std::signal(SIGPIPE, SIG_IGN);

        XimServer server(sys_dict, user_dict, font_engine, config, im_name);
        auto start_res = server.start(display_arg);
        if (!start_res) {
            std::cerr << "flypy xim error: " << start_res.error() << "\n";
            return 1;
        }
        std::cerr << "[flypy xim] Listening on X11 as @server=" << im_name
                  << " (export XMODIFIERS=\"@im=" << im_name
                  << "\" GTK_IM_MODULE=xim QT_IM_MODULE=xim)\n";
        return server.run_event_loop(&g_stop_requested);
    }

    std::cerr << "Unknown subcommand: " << subcmd << "\n\n";
    print_help(std::cerr);
    return 1;
}
