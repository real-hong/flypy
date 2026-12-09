#pragma once

#include "core/config.hpp"
#include "core/dictionary.hpp"
#include "ui/font_engine.hpp"

#include <iostream>
#include <string_view>

namespace flypy {

class CliRunner {
public:
    // Interactive REPL mode for testing & inspecting Shuangpin candidates
    static int run_repl(const SystemDictionary& sys_dict,
                        UserDictionary& user_dict,
                        const ImeConfig& config,
                        std::istream& in = std::cin,
                        std::ostream& out = std::cout);

    // Line-oriented JSON-Lines IPC pipe mode for Vim/Neovim/Emacs & scripted automation
    static int run_pipe(const SystemDictionary& sys_dict,
                        UserDictionary& user_dict,
                        const ImeConfig& config,
                        std::istream& in = std::cin,
                        std::ostream& out = std::cout);

    // Forward/reverse lookup tool: `flypy query <汉字 | 全拼 | 双拼码>`
    static int run_query(const SystemDictionary& sys_dict,
                         const UserDictionary* user_dict,
                         std::string_view query_arg,
                         std::ostream& out = std::cout);

    // CentOS 7 / No-Sudo environment self-check & setup guide: `flypy doctor`
    static int run_doctor(const SystemDictionary& sys_dict,
                          const UserDictionary& user_dict,
                          FontEngine& font_engine,
                          const ImeConfig& config,
                          std::ostream& out = std::cout);
};

} // namespace flypy
