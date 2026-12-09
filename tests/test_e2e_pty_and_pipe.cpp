#include "test_framework.hpp"
#include "core/platform_nosudo.hpp"
#include "embedded_resources.hpp"
#include "frontend/pty/pty_shell.hpp"

#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <string>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>
#include <vector>

using namespace flypy;

namespace {

// Helper: spawns `flypy` subprocess with stdin string and captures stdout + exit status
std::pair<int, std::string> run_flypy_subprocess(const std::vector<std::string>& args,
                                                 std::string_view stdin_payload = {}) {
    int in_pipe[2]{-1, -1};
    int out_pipe[2]{-1, -1};
    if (::pipe(in_pipe) != 0 || ::pipe(out_pipe) != 0) {
        return {-1, ""};
    }

    const pid_t pid = ::fork();
    if (pid == 0) {
        ::close(in_pipe[1]);
        ::close(out_pipe[0]);
        ::dup2(in_pipe[0], STDIN_FILENO);
        ::dup2(out_pipe[1], STDOUT_FILENO);
        ::close(in_pipe[0]);
        ::close(out_pipe[1]);

        std::vector<std::string> full_args;
        full_args.push_back(FLYPY_BIN_PATH);
        for (const auto& a : args) full_args.push_back(a);

        std::vector<char*> c_argv;
        for (auto& s : full_args) c_argv.push_back(s.data());
        c_argv.push_back(nullptr);

        ::execv(FLYPY_BIN_PATH, c_argv.data());
        _exit(127);
    }

    ::close(in_pipe[0]);
    ::close(out_pipe[1]);

    std::size_t written = 0;
    while (written < stdin_payload.size()) {
        const ssize_t nw = ::write(in_pipe[1], stdin_payload.data() + written, stdin_payload.size() - written);
        if (nw > 0) written += static_cast<std::size_t>(nw);
        else if (nw < 0 && errno == EINTR) continue;
        else break;
    }
    ::close(in_pipe[1]);

    std::string out;
    char buf[4096];
    while (true) {
        const ssize_t nr = ::read(out_pipe[0], buf, sizeof(buf));
        if (nr > 0) out.append(buf, static_cast<std::size_t>(nr));
        else if (nr < 0 && errno == EINTR) continue;
        else break;
    }
    ::close(out_pipe[0]);

    int wstatus = 0;
    (void)::waitpid(pid, &wstatus, 0);
    const int code = WIFEXITED(wstatus) ? WEXITSTATUS(wstatus) : -1;
    return {code, out};
}

void write_slow_keys(int fd, std::string_view bytes, int delay_us = 2500) {
    for (char c : bytes) {
        while (::write(fd, &c, 1) < 0 && errno == EINTR) {}
        if (delay_us > 0) ::usleep(static_cast<useconds_t>(delay_us));
    }
}

} // namespace

FLYPY_TEST(E2EPtyAndPipe, JsonPipeQueryAndDoctorSubprocesses) {
    // 1. flypy query
    {
        const auto [rc, out] = run_flypy_subprocess({"query", "小鹤双拼"});
        EXPECT_EQ(rc, 0);
        EXPECT_NE(out.find("xiao'he'shuang'pin"), std::string::npos);
        EXPECT_NE(out.find("xn'he'ul'pb"), std::string::npos);
        EXPECT_NE(out.find("xhup"), std::string::npos);
    }

    // 2. flypy doctor (with writable XDG_DATA_HOME in /tmp set by test_main)
    {
        const auto [rc, out] = run_flypy_subprocess({"doctor"});
        EXPECT_EQ(rc, 0);
        EXPECT_NE(out.find("Embedded 16x16 Regular pack: READY"), std::string::npos);
    }

    // 3. flypy pipe interactive JSON-Lines session
    {
        const std::string cmds =
            "{\"op\":\"keys\",\"keys\":\"xnheulpb \"}\n"
            "{\"op\":\"keys\",\"keys\":\"pcdekk \"}\n"
            "{\"op\":\"toggle\"}\n"
            "{\"op\":\"keys\",\"keys\":\"CentOS7\"}\n"
            "{\"op\":\"quit\"}\n";
        const auto [rc, out] = run_flypy_subprocess({"pipe"}, cmds);
        EXPECT_EQ(rc, 0);
        EXPECT_NE(out.find("\"committed\":\"小鹤双拼\""), std::string::npos);
        EXPECT_NE(out.find("\"committed\":\"跑得快\""), std::string::npos);
        EXPECT_NE(out.find("\"mode\":\"en\""), std::string::npos);
        EXPECT_NE(out.find("\"committed\":\"CentOS7\""), std::string::npos);
    }
}

FLYPY_TEST(E2EPtyAndPipe, PtyChineseTypingBracketedPasteBurstPasteAndExitCode) {
    // Create an outer PTY to drive `flypy shell` exactly like an SSH session!
    const auto outer_pty = allocate_pty_nosudo();
    ASSERT_TRUE(outer_pty.has_value());
    const int outer_master = outer_pty->master_fd;
    const int outer_slave = ::open(outer_pty->slave_path.c_str(), O_RDWR | O_NOCTTY);
    ASSERT_GE(outer_slave, 0);

    // Put outer PTY into raw mode (disabling outer line-discipline echo!) and 24x80 window size
    struct termios raw_t{};
    if (::tcgetattr(outer_slave, &raw_t) == 0) {
        ::cfmakeraw(&raw_t);
        (void)::tcsetattr(outer_slave, TCSANOW, &raw_t);
    }
    struct winsize ws{.ws_row = 24, .ws_col = 80, .ws_xpixel = 0, .ws_ypixel = 0};
    (void)::ioctl(outer_slave, TIOCSWINSZ, &ws);

    const std::string cap_file = "/tmp/flypy_pty_cap_" + std::to_string(static_cast<long>(::getpid())) + ".txt";
    ::unlink(cap_file.c_str());

    // Spawn `flypy shell` running a shell command that records TIOCGWINSZ rows + stdin lines to `cap_file` and exits 42!
    const std::string child_script =
        "stty -echo raw; "
        "stty size > " + cap_file + "; "
        "head -c 71 >> " + cap_file + "; "
        "exit 42";

    const pid_t pid = ::fork();
    ASSERT_GE(pid, 0);
    if (pid == 0) {
        ::close(outer_master);
        ::dup2(outer_slave, STDIN_FILENO);
        ::dup2(outer_slave, STDOUT_FILENO);
        ::dup2(outer_slave, STDERR_FILENO);
        if (outer_slave > 2) ::close(outer_slave);

        execl(FLYPY_BIN_PATH, FLYPY_BIN_PATH, "shell", "--", "/bin/sh", "-c", child_script.c_str(), nullptr);
        _exit(127);
    }
    ::close(outer_slave);

    // Wait briefly for child shell `stty -echo raw` startup while draining initial status bar output
    std::string outer_screen_stream;
    auto drain_outer = [&](int wait_ms) {
        struct pollfd pfd{.fd = outer_master, .events = POLLIN, .revents = 0};
        const std::int64_t deadline = monotonic_ms() + wait_ms;
        while (monotonic_ms() < deadline) {
            if (::poll(&pfd, 1, 20) > 0 && (pfd.revents & POLLIN) != 0) {
                char buf[4096];
                const ssize_t n = ::read(outer_master, buf, sizeof(buf));
                if (n > 0) outer_screen_stream.append(buf, static_cast<std::size_t>(n));
                else break;
            }
        }
    };
    drain_outer(180);

    // 1. Type "xnheulpb " -> commits "小鹤双拼" (12 UTF-8 bytes)
    write_slow_keys(outer_master, "xnheulpb ");
    drain_outer(60);

    // 2. Type "pcdekk " -> commits "跑得快" (9 UTF-8 bytes)
    write_slow_keys(outer_master, "pcdekk ");
    drain_outer(60);

    // 3. Send Bracketed Paste in Chinese mode -> MUST pass straight through as exact 34 ASCII bytes!
    //    Payload: "https://centos.org:8080/test_1.py\n" (34 bytes)
    const std::string bp = "\x1b[200~https://centos.org:8080/test_1.py\n\x1b[201~";
    ASSERT_EQ(::write(outer_master, bp.data(), bp.size()), static_cast<ssize_t>(bp.size()));
    drain_outer(60);

    // 4. Send 16-byte single-write ASCII burst paste in IdleChinese -> MUST pass straight through untouched!
    const std::string burst = "BURST_code_123!\n"; // 16 bytes -> total = 12 + 9 + 34 + 16 = 71 bytes!
    ASSERT_EQ(::write(outer_master, burst.data(), burst.size()), static_cast<ssize_t>(burst.size()));

    // Drain until child exits and verify exact exit code 42
    int wstatus = 0;
    const std::int64_t wait_deadline = monotonic_ms() + 4000;
    bool exited = false;
    while (monotonic_ms() < wait_deadline) {
        drain_outer(40);
        if (::waitpid(pid, &wstatus, WNOHANG) == pid) {
            exited = true;
            break;
        }
    }
    ::close(outer_master);
    ASSERT_TRUE(exited);
    ASSERT_TRUE(WIFEXITED(wstatus));
    EXPECT_EQ(WEXITSTATUS(wstatus), 42);

    // Verify status bar scroll-region setup was emitted on outer screen (`\x1b[1;23r`)
    EXPECT_NE(outer_screen_stream.find("\x1b[1;23r"), std::string::npos);

    // Verify child saw `23 80` (real_rows - 1 = 23!) AND exact UTF-8 + pasted bytes!
    FILE* fp = std::fopen(cap_file.c_str(), "rb");
    ASSERT_TRUE(fp != nullptr);
    std::string cap_content(512, '\0');
    const std::size_t nread = std::fread(cap_content.data(), 1, cap_content.size(), fp);
    std::fclose(fp);
    cap_content.resize(nread);
    ::unlink(cap_file.c_str());

    EXPECT_EQ(cap_content, "23 80\n小鹤双拼跑得快https://centos.org:8080/test_1.py\nBURST_code_123!\n");
}

FLYPY_TEST(E2EPtyAndPipe, Bidirectional128KBFloodDeadlockFreeAndInlineDecstbmRewrite) {
    // 128 KB single-burst echo flood against `/bin/cat` + `\x1b[r` inline clamping check
    int in_pipe[2]{-1, -1};
    int out_pipe[2]{-1, -1};
    ASSERT_EQ(::pipe(in_pipe), 0);
    ASSERT_EQ(::pipe(out_pipe), 0);

    const pid_t pid = ::fork();
    ASSERT_GE(pid, 0);
    if (pid == 0) {
        ::close(in_pipe[1]);
        ::close(out_pipe[0]);
        ::dup2(in_pipe[0], STDIN_FILENO);
        ::dup2(out_pipe[1], STDOUT_FILENO);
        ::close(in_pipe[0]);
        ::close(out_pipe[1]);

        // Child outputs \x1b[r and \x1b[2J, then acts as `cat` echoing 128 KB!
        execl(FLYPY_BIN_PATH, FLYPY_BIN_PATH, "shell", "--",
              "/bin/sh", "-c", "stty raw -echo; printf '\\033[r\\033[2J'; exec /bin/cat", nullptr);
        _exit(127);
    }
    ::close(in_pipe[0]);
    ::close(out_pipe[1]);

    // Prepare 128 KB deterministic payload
    constexpr std::size_t kFloodSize = 128 * 1024;
    std::string payload(kFloodSize, '\0');
    for (std::size_t i = 0; i < kFloodSize; ++i) {
        payload[i] = static_cast<char>('A' + (i % 26));
    }

    // Make parent ends non-blocking and drive both write(128KB) & read concurrently under 4s deadline
    (void)::fcntl(in_pipe[1], F_SETFL, O_NONBLOCK);
    (void)::fcntl(out_pipe[0], F_SETFL, O_NONBLOCK);

    std::size_t sent = 0;
    std::string received;
    received.reserve(kFloodSize + 16384);

    const std::int64_t deadline = monotonic_ms() + 4000;
    bool in_closed = false;
    while (monotonic_ms() < deadline) {
        struct pollfd pfds[2]{
            {.fd = in_closed ? -1 : in_pipe[1], .events = POLLOUT, .revents = 0},
            {.fd = out_pipe[0], .events = POLLIN, .revents = 0},
        };
        const int prc = ::poll(pfds, 2, 100);
        if (prc < 0 && errno == EINTR) continue;

        if (!in_closed && (pfds[0].revents & POLLOUT) != 0) {
            const ssize_t nw = ::write(in_pipe[1], payload.data() + sent, payload.size() - sent);
            if (nw > 0) {
                sent += static_cast<std::size_t>(nw);
                if (sent >= payload.size()) {
                    // Close stdin so `/bin/cat` sees EOF after echoing all 128 KB
                    // Wait: on PTY, `/bin/cat` in `stty raw` needs VEOF or `kill`; instead check once all 128KB arrived!
                    ::close(in_pipe[1]);
                    in_closed = true;
                }
            }
        }

        if ((pfds[1].revents & (POLLIN | POLLHUP)) != 0) {
            char rbuf[16384];
            const ssize_t nr = ::read(out_pipe[0], rbuf, sizeof(rbuf));
            if (nr > 0) {
                received.append(rbuf, static_cast<std::size_t>(nr));
                // Count how many 'A'..'Z' payload bytes have echoed back
                std::size_t az_count = 0;
                for (char c : received) {
                    if (c >= 'A' && c <= 'Z') ++az_count;
                }
                if (az_count >= kFloodSize) {
                    break;
                }
            } else if (nr == 0) {
                break;
            }
        }
    }

    if (!in_closed) ::close(in_pipe[1]);
    ::close(out_pipe[0]);
    ::kill(pid, SIGTERM);
    int wstatus = 0;
    (void)::waitpid(pid, &wstatus, 0);

    EXPECT_EQ(sent, kFloodSize);
    // Verify child's `\x1b[r` was rewritten inline to `\x1b[1;23r` (default 24-1 = 23 rows)!
    EXPECT_NE(received.find("\x1b[1;23r"), std::string::npos);

    std::size_t echoed_az = 0;
    for (char c : received) {
        if (c >= 'A' && c <= 'Z') ++echoed_az;
    }
    EXPECT_GE(echoed_az, kFloodSize);
}
