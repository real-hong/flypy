#include "test_framework.hpp"
#include "core/platform_nosudo.hpp"

#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <iostream>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>

namespace {

void remove_dir_recursive(const std::string& path) noexcept {
    DIR* d = ::opendir(path.c_str());
    if (d != nullptr) {
        while (const dirent* e = ::readdir(d)) {
            if (std::strcmp(e->d_name, ".") == 0 || std::strcmp(e->d_name, "..") == 0) continue;
            const std::string child = path + "/" + e->d_name;
            struct stat st{};
            if (::lstat(child.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
                remove_dir_recursive(child);
            } else {
                (void)::unlink(child.c_str());
            }
        }
        ::closedir(d);
    }
    (void)::rmdir(path.c_str());
}

} // namespace

int main(int argc, char** argv) {
    // Isolate XDG directories inside /tmp so tests never touch user's real $HOME and work inside sandboxes
    const std::string test_root = "/tmp/flypy_ut_" + std::to_string(static_cast<long>(::getpid()));
    const std::string cfg_home = test_root + "/config";
    const std::string data_home = test_root + "/data";
    (void)flypy::ensure_dir_recursive(cfg_home);
    (void)flypy::ensure_dir_recursive(data_home);
    ::setenv("XDG_CONFIG_HOME", cfg_home.c_str(), 1);
    ::setenv("XDG_DATA_HOME", data_home.c_str(), 1);

    std::string filter;
    for (int i = 1; i < argc; ++i) {
        std::string_view arg(argv[i]);
        if (arg.starts_with("--filter=")) {
            filter = std::string(arg.substr(9));
        }
    }

    int passed = 0;
    int failed = 0;
    const std::int64_t t_all = flypy::monotonic_ms();

    for (const auto& tc : flypy::test::registry()) {
        const std::string full_name = tc.suite + "." + tc.name;
        if (!filter.empty() && full_name.find(filter) == std::string::npos) {
            continue;
        }

        flypy::test::current_test_failures() = 0;
        const std::int64_t t0 = flypy::monotonic_ms();
        std::cout << "[ RUN      ] " << full_name << std::flush;

        try {
            tc.fn();
        } catch (const flypy::test::TestFailure&) {
            // Already logged
        } catch (const std::exception& ex) {
            ++flypy::test::current_test_failures();
            std::cerr << "\n  [EXCEPTION] Uncaught std::exception: " << ex.what() << "\n";
        } catch (...) {
            ++flypy::test::current_test_failures();
            std::cerr << "\n  [EXCEPTION] Uncaught unknown exception\n";
        }

        const std::int64_t dt = flypy::monotonic_ms() - t0;
        if (flypy::test::current_test_failures() == 0) {
            ++passed;
            std::cout << " [ OK ] (" << dt << " ms)\n";
        } else {
            ++failed;
            std::cout << " [FAILED] (" << dt << " ms)\n";
        }
    }

    const std::int64_t total_dt = flypy::monotonic_ms() - t_all;
    std::cout << "\n========================================\n"
              << "Flypy Test Summary: " << passed << " passed, " << failed << " failed ("
              << total_dt << " ms total)\n"
              << "========================================\n";

    remove_dir_recursive(test_root);
    return (failed == 0) ? 0 : 1;
}
