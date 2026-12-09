#include "test_framework.hpp"
#include "core/config.hpp"
#include "core/dictionary.hpp"
#include "core/platform_nosudo.hpp"
#include "embedded_resources.hpp"
#include "frontend/cli/cli_runner.hpp"
#include "frontend/pty/pty_shell.hpp"

#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <sstream>
#include <string>
#include <sys/ioctl.h>
#include <sys/stat.h>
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

FLYPY_TEST(E2EPtyAndPipe, PipeAllOpsUnicodeJsonEscapesAndReplInteractive) {
    // 1. Complete `flypy pipe` JSON-Lines coverage (M7):
    //    \uXXXX BMP + surrogate pair ExtB, leading spaces & CRLF, named keys, unknown key non-destructive error,
    //    reset, decode (uppercase), query ("lüe"), plain-text decode line, unknown op, and EOF flush!
    {
        const std::string cmds =
            "  {\"op\":\"query\",\"text\":\"\\u5c0f\\u9e64\"}\r\n"
            "{\"op\":\"query\",\"text\":\"\\uD86E\\uDEC7\"}\n"
            "{\"op\":\"query\",\"text\":\"l\\u00fce\"}\n"
            "{\"op\":\"decode\",\"code\":\"XNHE\"}\n"
            "xnheulpb\r\n"
            "{\"op\":\"keys\",\"keys\":\"xnhe\"}\n"
            "{\"op\":\"key\",\"key\":\"UnknownBogusKey\"}\n"
            "{\"op\":\"key\",\"key\":\"Down\"}\n"
            "{\"op\":\"key\",\"key\":\"Home\"}\n"
            "{\"op\":\"key\",\"key\":\"Ctrl+1\"}\n"
            "{\"op\":\"reset\"}\n"
            "{\"op\":\"bogus_op\"}\n";
        const auto [rc, out] = run_flypy_subprocess({"pipe"}, cmds);
        EXPECT_EQ(rc, 0);
        EXPECT_NE(out.find("\"pinyin\":\"xiao'he\""), std::string::npos);
        EXPECT_NE(out.find("\"input\":\"𫫇\""), std::string::npos);
        EXPECT_NE(out.find("\"pinyin\":\"lve\",\"flypy\":\"lt\""), std::string::npos);
        EXPECT_NE(out.find("\"mnemonic\":"), std::string::npos);
        EXPECT_NE(out.find("\"code\":\"XNHE\",\"candidates\":[\"小鹤\""), std::string::npos);
        EXPECT_NE(out.find("\"code\":\"xnheulpb\",\"candidates\":[\"小鹤双拼\""), std::string::npos);
        // Unknown key MUST return ok:false without destroying active "xn'he" preedit!
        EXPECT_NE(out.find("{\"ok\":false,\"error\":\"unknown key\"}"), std::string::npos);
        EXPECT_NE(out.find("\"preedit\":\"xn'he\""), std::string::npos);
        EXPECT_NE(out.find("{\"ok\":false,\"error\":\"unknown op\"}"), std::string::npos);
    }

    // 2. `flypy query` edge cases & `flypy doctor` read-only directory exit status (M3, M13)
    {
        const auto [rc_noarg, _] = run_flypy_subprocess({"query"});
        EXPECT_EQ(rc_noarg, 1);

        const auto [rc_py, out_py] = run_flypy_subprocess({"query", "shuang"});
        EXPECT_EQ(rc_py, 0);
        EXPECT_NE(out_py.find("小鹤双拼: ul"), std::string::npos);
        EXPECT_NE(out_py.find("键位口诀:"), std::string::npos);

        const auto [rc_lo, out_lo] = run_flypy_subprocess({"query", "lo"});
        EXPECT_EQ(rc_lo, 0);
        EXPECT_NE(out_lo.find("luo/lo"), std::string::npos);

        const auto [rc_help, out_help] = run_flypy_subprocess({"--help"});
        EXPECT_EQ(rc_help, 0);
        EXPECT_NE(out_help.find("flypy shell"), std::string::npos);

        const auto [rc_bad, _bad] = run_flypy_subprocess({"unknown-subcmd"});
        EXPECT_EQ(rc_bad, 1);
    }

    // 3. Direct in-process test of `CliRunner::run_repl`
    {
        SystemDictionary sys;
        ASSERT_TRUE(sys.load_from_memory(embedded::system_dictionary_bytes(), false).has_value());
        const std::string ufile = "/tmp/flypy_repl_ud_" + std::to_string(static_cast<long>(::getpid())) + ".tsv";
        ::unlink(ufile.c_str());
        UserDictionary udict;
        ASSERT_TRUE(udict.load(ufile));

        std::istringstream in(
            "xnhe\r\n"
            ":reset\n"
            "xnheulpb \n"
            ":toggle\n"
            "abc\n"
            ":toggle\n"
            ":q lüe\n"
            ":quit\n");
        std::ostringstream out;
        EXPECT_EQ(CliRunner::run_repl(sys, udict, ImeConfig{}, in, out), 0);
        const std::string s = out.str();
        EXPECT_NE(s.find("Preedit:   xn'he"), std::string::npos);
        EXPECT_NE(s.find("Committed: 小鹤双拼"), std::string::npos);
        EXPECT_NE(s.find("[鹤|英]>"), std::string::npos);
        EXPECT_NE(s.find("Committed: abc"), std::string::npos);
        EXPECT_NE(s.find("标准全拼: lve"), std::string::npos);
        ::unlink(ufile.c_str());
    }
}

FLYPY_TEST(E2EPtyAndPipe, PtyMouseAltScreenCursorSigwinchSigpipeAndBackpressure) {
    // 1. X10 mouse packet (\x1b[M...), split Bracketed Paste, rxvt Alt+Arrow (\x1b\x1b[D),
    //    stray high byte (\xE4), alt-screen ?1049l cursor preservation, XTRESTORE \x1b[?47r passthrough,
    //    and SIGWINCH dynamic resize (H9, H10, M16, M17, M18)!
    {
        const auto outer_pty = allocate_pty_nosudo();
        ASSERT_TRUE(outer_pty.has_value());
        const int outer_master = outer_pty->master_fd;
        const int outer_slave = ::open(outer_pty->slave_path.c_str(), O_RDWR | O_NOCTTY);
        ASSERT_GE(outer_slave, 0);

        struct termios raw_t{};
        if (::tcgetattr(outer_slave, &raw_t) == 0) {
            ::cfmakeraw(&raw_t);
            (void)::tcsetattr(outer_slave, TCSANOW, &raw_t);
        }
        struct winsize ws{.ws_row = 24, .ws_col = 80, .ws_xpixel = 0, .ws_ypixel = 0};
        (void)::ioctl(outer_slave, TIOCSWINSZ, &ws);

        const std::string cap_file = "/tmp/flypy_pty_adv_" + std::to_string(static_cast<long>(::getpid())) + ".bin";
        const std::string sz_file = cap_file + ".sz";
        ::unlink(cap_file.c_str());
        ::unlink(sz_file.c_str());

        // Child emits READY + XTRESTORE \x1b[?47r + \x1b(B + ?1049h/?1049l, reads exact 23 bytes, then logs resized stty size!
        const std::string child_script =
            "stty -echo raw; "
            "printf 'RDY\\033[?47r\\033(B\\033[?1049h\\033[?1049l'; "
            "head -c 23 > " + cap_file + "; "
            "sleep 0.08; "
            "stty size > " + sz_file + "; "
            "exit 0";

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

        std::string screen;
        auto drain = [&](int ms) {
            struct pollfd pfd{.fd = outer_master, .events = POLLIN, .revents = 0};
            const std::int64_t dl = monotonic_ms() + ms;
            while (monotonic_ms() < dl) {
                if (::poll(&pfd, 1, 15) > 0 && (pfd.revents & POLLIN) != 0) {
                    char buf[4096];
                    const ssize_t n = ::read(outer_master, buf, sizeof(buf));
                    if (n > 0) screen.append(buf, static_cast<std::size_t>(n));
                    else break;
                }
            }
        };
        // Wait for child READY sentinel instead of blind sleep
        const std::int64_t rdy_dl = monotonic_ms() + 3000;
        while (monotonic_ms() < rdy_dl && screen.find("RDY") == std::string::npos) {
            drain(25);
        }
        ASSERT_NE(screen.find("RDY"), std::string::npos);

        // (a) Classic X10 mouse click `\x1b[M\x20\x58\x6e` (6 bytes, coords 'X', 'n') -> MUST pass intact (6B)!
        write_slow_keys(outer_master, std::string_view("\x1b[M\x20\x58\x6e", 6), 1500);
        // (b) rxvt Alt+Left `\x1b\x1b[D` (4 bytes) -> MUST pass intact without leaking "【D" (4B)!
        write_slow_keys(outer_master, "\x1b\x1b[D", 1500);
        // (c) Stray truncated UTF-8 lead byte `\xE4` followed by `"xn "` -> flushes `\xE4` (1B) + commits `"小"` (3B) = 4B!
        write_slow_keys(outer_master, "\xE4xn ", 2000);
        // (d) Split 1-byte chunked Bracketed Paste `\x1b[200~PASTE_99!\x1b[201~` -> 9B (`PASTE_99!`)! Total = 6+4+4+9 = 23B!
        write_slow_keys(outer_master, "\x1b[200~PASTE_99!\x1b[201~", 1000);

        drain(40);
        // Trigger dynamic SIGWINCH resize 24x80 -> 32x100 -> child must observe "31 100" via self-pipe wakeup!
        struct winsize ws_new{.ws_row = 32, .ws_col = 100, .ws_xpixel = 0, .ws_ypixel = 0};
        (void)::ioctl(outer_master, TIOCSWINSZ, &ws_new);
        ::kill(pid, SIGWINCH);

        int wstatus = 0;
        const std::int64_t exit_dl = monotonic_ms() + 4000;
        bool done = false;
        while (monotonic_ms() < exit_dl) {
            drain(30);
            if (::waitpid(pid, &wstatus, WNOHANG) == pid) {
                done = true;
                break;
            }
        }
        ::close(outer_master);
        ASSERT_TRUE(done);
        EXPECT_TRUE(WIFEXITED(wstatus) && WEXITSTATUS(wstatus) == 0);

        // Verify XTRESTORE `\x1b[?47r` was NOT corrupted into DECSTBM, and `?1049l` wrapped DECSTBM in `\x1b7..\x1b8`!
        EXPECT_NE(screen.find("\x1b[?47r"), std::string::npos);
        EXPECT_NE(screen.find("\x1b[?1049l\x1b" "7\x1b[1;23r\x1b" "8"), std::string::npos);
        EXPECT_NE(screen.find("\x1b[?6l\x1b[?7l"), std::string::npos);
        EXPECT_NE(screen.find("\x1b[1;31r"), std::string::npos);

        FILE* fp = std::fopen(cap_file.c_str(), "rb");
        ASSERT_TRUE(fp != nullptr);
        std::string cap(128, '\0');
        cap.resize(std::fread(cap.data(), 1, cap.size(), fp));
        std::fclose(fp);
        ::unlink(cap_file.c_str());
        EXPECT_EQ(cap, std::string("\x1b[M\x20\x58\x6e", 6) + "\x1b\x1b[D\xE4小PASTE_99!");

        FILE* sfp = std::fopen(sz_file.c_str(), "rb");
        ASSERT_TRUE(sfp != nullptr);
        std::string sz_str(64, '\0');
        sz_str.resize(std::fread(sz_str.data(), 1, sz_str.size(), sfp));
        std::fclose(sfp);
        ::unlink(sz_file.c_str());
        EXPECT_EQ(sz_str, "31 100\n");
    }

    // 2. Regression for H8 (SIGPIPE & SIGTERM outer cooked termios restoration) & H11 (>128KB backpressure + POLLHUP)!
    {
        // (a) Broken stdout pipe while stdin is a cooked TTY: flypy MUST NOT die of SIGPIPE and MUST restore ECHO|ICANON!
        const auto tty_pty = allocate_pty_nosudo();
        ASSERT_TRUE(tty_pty.has_value());
        const int t_master = tty_pty->master_fd;
        const int t_slave = ::open(tty_pty->slave_path.c_str(), O_RDWR | O_NOCTTY);
        ASSERT_GE(t_slave, 0);

        struct termios cooked{};
        ASSERT_EQ(::tcgetattr(t_slave, &cooked), 0);
        cooked.c_lflag |= static_cast<tcflag_t>(ECHO | ICANON);
        ASSERT_EQ(::tcsetattr(t_slave, TCSANOW, &cooked), 0);

        int broken_out[2]{-1, -1};
        ASSERT_EQ(::pipe(broken_out), 0);

        const pid_t pid_pipe = ::fork();
        ASSERT_GE(pid_pipe, 0);
        if (pid_pipe == 0) {
            ::close(t_master);
            ::close(broken_out[0]);
            ::dup2(t_slave, STDIN_FILENO);
            ::dup2(broken_out[1], STDOUT_FILENO);
            if (t_slave > 2) ::close(t_slave);
            ::close(broken_out[1]);
            execl(FLYPY_BIN_PATH, FLYPY_BIN_PATH, "shell", "--", "/bin/sh", "-c", "yes X | head -c 32768", nullptr);
            _exit(127);
        }
        ::close(broken_out[1]);
        // Close reader immediately so `flypy shell` hits EPIPE on write(out_fd)!
        ::close(broken_out[0]);

        int wst = 0;
        ASSERT_EQ(::waitpid(pid_pipe, &wst, 0), pid_pipe);
        // Must exit normally (NOT killed by SIGPIPE!) and restore ECHO | ICANON on t_slave!
        EXPECT_TRUE(WIFEXITED(wst));
        struct termios after_pipe{};
        ASSERT_EQ(::tcgetattr(t_slave, &after_pipe), 0);
        EXPECT_NE((after_pipe.c_lflag & (ECHO | ICANON)), 0u);
        ::close(t_slave);
        ::close(t_master);

        // (b) > 128 KB child burst + immediate child exit while parent delays draining out_pipe (H11 POLLHUP backpressure)
        int in_p[2]{-1, -1};
        int out_p[2]{-1, -1};
        ASSERT_EQ(::pipe(in_p), 0);
        ASSERT_EQ(::pipe(out_p), 0);
        const pid_t pid_bp = ::fork();
        ASSERT_GE(pid_bp, 0);
        if (pid_bp == 0) {
            ::close(in_p[1]);
            ::close(out_p[0]);
            ::dup2(in_p[0], STDIN_FILENO);
            ::dup2(out_p[1], STDOUT_FILENO);
            ::close(in_p[0]);
            ::close(out_p[1]);
            execl(FLYPY_BIN_PATH, FLYPY_BIN_PATH, "shell", "--no-status-bar", "--",
                  "/bin/sh", "-c", "dd if=/dev/zero bs=1024 count=160 2>/dev/null | tr '\\0' 'Z'", nullptr);
            _exit(127);
        }
        ::close(in_p[0]);
        ::close(in_p[1]);
        ::close(out_p[1]);

        // Pause 60ms so child writes 160 KB into PTY + exits (POLLHUP) while out_p is backpressured
        ::usleep(60000);
        std::size_t z_cnt = 0;
        char rbuf[16384];
        while (true) {
            const ssize_t n = ::read(out_p[0], rbuf, sizeof(rbuf));
            if (n > 0) {
                for (ssize_t i = 0; i < n; ++i) {
                    if (rbuf[i] == 'Z') ++z_cnt;
                }
            } else if (n < 0 && errno == EINTR) {
                continue;
            } else {
                break;
            }
        }
        ::close(out_p[0]);
        int wst_bp = 0;
        ASSERT_EQ(::waitpid(pid_bp, &wst_bp, 0), pid_bp);
        EXPECT_TRUE(WIFEXITED(wst_bp) && WEXITSTATUS(wst_bp) == 0);
        EXPECT_EQ(z_cnt, 160u * 1024u);
    }
}
