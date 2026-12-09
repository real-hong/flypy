#include "test_framework.hpp"
#include "core/platform_nosudo.hpp"

#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <string>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

namespace {

// Runs `FLYPY_BIN_PATH` inside a child process where a strict Linux 3.10 seccomp-bpf filter
// is installed *BEFORE* `execve()`, returning ENOSYS for EVERY x86_64 syscall with nr >= 314!
std::pair<int, std::string>
exec_under_centos7_linux310_seccomp(const std::vector<std::string>& args,
                                    std::string_view stdin_data = {}) {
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

        if (::prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0) {
            _exit(201);
        }

        // BPF program simulating CentOS 7 Linux 3.10.0 syscall table:
        //   1. Validate arch == AUDIT_ARCH_X86_64 (using Linux 3.5+ SECCOMP_RET_KILL for CentOS 7 header compat)
        //   2. Reject x32 ABI syscalls (nr >= 0x40000000)
        //   3. If nr == 59 (__NR_execve), ALLOW
        //   4. If nr >= 314 (all post-Linux-3.10 syscalls: rseq, getrandom, statx, clone3,
        //      openat2, close_range, faccessat2, fchmodat2, memfd_create, etc.), return ERRNO(ENOSYS)!
        //   5. If nr == 16 (__NR_ioctl) and request == 0x5441 (Linux 4.13+ TIOCGPTPEER), return ERRNO(ENOSYS)!
        //   6. Otherwise ALLOW
        struct sock_filter filter[] = {
            BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, arch)),
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, AUDIT_ARCH_X86_64, 1, 0),
            BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_KILL),

            BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, nr)),
            BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, 0x40000000u, 0, 1),
            BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_KILL),

            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 59 /* __NR_execve */, 5, 0),
            BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, 314, 3, 0),
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 16 /* __NR_ioctl */, 0, 3),
            BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, args[1])),
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 0x5441u /* TIOCGPTPEER */, 0, 1),
            BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | (ENOSYS & SECCOMP_RET_DATA)),
            BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
        };
        struct sock_fprog prog{
            .len = static_cast<unsigned short>(sizeof(filter) / sizeof(filter[0])),
            .filter = filter,
        };

        if (::prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &prog) != 0) {
            // If outer container disallows nested seccomp, exit with dedicated skip marker 202
            if (errno == EACCES || errno == EINVAL || errno == EPERM) {
                _exit(202);
            }
            _exit(203);
        }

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

    if (!stdin_data.empty()) {
        (void)::write(in_pipe[1], stdin_data.data(), stdin_data.size());
    }
    ::close(in_pipe[1]);

    std::string output;
    char buf[4096];
    while (true) {
        const ssize_t n = ::read(out_pipe[0], buf, sizeof(buf));
        if (n > 0) output.append(buf, static_cast<std::size_t>(n));
        else if (n < 0 && errno == EINTR) continue;
        else break;
    }
    ::close(out_pipe[0]);

    int wstatus = 0;
    (void)::waitpid(pid, &wstatus, 0);
    if (!WIFEXITED(wstatus)) {
        return {-1, output};
    }
    return {WEXITSTATUS(wstatus), output};
}

} // namespace

FLYPY_TEST(CentOS7AbiSeccomp, PreExecveLinux310SyscallEnvelopeFullWorkflow) {
    // 1. Test `flypy query` from _start / __tls_init_tp (SYS_rseq -> ENOSYS) through exit
    {
        const auto [rc, out] = exec_under_centos7_linux310_seccomp({"query", "小鹤双拼"});
        if (rc == 202) {
            std::cout << " (nested seccomp blocked by outer host sandbox; skipped) ";
            return;
        }
        ASSERT_EQ(rc, 0);
        EXPECT_NE(out.find("xn'he'ul'pb"), std::string::npos);
    }

    // 2. Test `flypy pipe` with full Beam Viterbi decoding + UserDictionary atomic write/rename under Linux 3.10
    {
        const std::string cmds =
            "{\"op\":\"keys\",\"keys\":\"pcdekk \"}\n"
            "{\"op\":\"keys\",\"keys\":\"xnhe2\"}\n"
            "{\"op\":\"quit\"}\n";
        const auto [rc, out] = exec_under_centos7_linux310_seccomp({"pipe"}, cmds);
        ASSERT_EQ(rc, 0);
        EXPECT_NE(out.find("\"committed\":\"跑得快\""), std::string::npos);
    }

    // 3. Test `flypy doctor` directory creation & font discovery under Linux 3.10
    {
        const auto [rc, out] = exec_under_centos7_linux310_seccomp({"doctor"});
        ASSERT_EQ(rc, 0);
        EXPECT_NE(out.find("READY"), std::string::npos);
    }

    // 4. Test `/dev/ptmx` PTY allocation (`TIOCSPTLCK` + `TIOCGPTN`, no `TIOCGPTPEER`) under Linux 3.10
    //    (both `--no-status-bar` and active status-bar self-pipe / DECSTBM mode!)
    {
        const auto [rc, out] = exec_under_centos7_linux310_seccomp(
            {"shell", "--no-status-bar", "--", "/bin/echo", "CENTOS7_PTY_310_OK"});
        ASSERT_EQ(rc, 0);
        EXPECT_NE(out.find("CENTOS7_PTY_310_OK"), std::string::npos);

        const auto [rc2, out2] = exec_under_centos7_linux310_seccomp(
            {"shell", "--", "/bin/echo", "CENTOS7_STATUSBAR_310_OK"});
        ASSERT_EQ(rc2, 0);
        EXPECT_NE(out2.find("CENTOS7_STATUSBAR_310_OK"), std::string::npos);
    }
}

FLYPY_TEST(CentOS7AbiSeccomp, PlatformNosudoHomeXdgEnsureDirHostsAndEndianness) {
    using namespace flypy;

    // Save current env vars and restore on exit
    auto save_env = [](const char* k) -> std::pair<bool, std::string> {
        const char* v = std::getenv(k);
        return (v != nullptr) ? std::make_pair(true, std::string(v)) : std::make_pair(false, std::string{});
    };
    auto restore_env = [](const char* k, const std::pair<bool, std::string>& s) {
        if (s.first) ::setenv(k, s.second.c_str(), 1);
        else ::unsetenv(k);
    };
    const auto old_home = save_env("HOME");
    const auto old_xcfg = save_env("XDG_CONFIG_HOME");
    const auto old_xdat = save_env("XDG_DATA_HOME");

    // 1. XDG Base Directory Specification: absolute paths accepted, empty & relative paths rejected (M14)
    ::setenv("HOME", "/tmp/flypy_fake_home", 1);
    EXPECT_EQ(get_home_dir(), "/tmp/flypy_fake_home");

    ::setenv("XDG_CONFIG_HOME", "/tmp/flypy_abs_cfg", 1);
    ::setenv("XDG_DATA_HOME", "/tmp/flypy_abs_dat", 1);
    EXPECT_EQ(get_xdg_config_dir(), "/tmp/flypy_abs_cfg/flypy");
    EXPECT_EQ(get_xdg_data_dir(), "/tmp/flypy_abs_dat/flypy");

    ::setenv("XDG_CONFIG_HOME", "relative/cfg_path", 1);
    ::setenv("XDG_DATA_HOME", "relative/data_path", 1);
    EXPECT_EQ(get_xdg_config_dir(), "/tmp/flypy_fake_home/.config/flypy");
    EXPECT_EQ(get_xdg_data_dir(), "/tmp/flypy_fake_home/.local/share/flypy");

    ::setenv("HOME", "relative_home", 1);
    const std::string fallback_home = get_home_dir();
    EXPECT_FALSE(fallback_home.empty());
    EXPECT_EQ(fallback_home.front(), '/');
    EXPECT_NE(fallback_home, "/tmp"); // Never bare shared "/tmp" even if UID missing from /etc/passwd

    restore_env("HOME", old_home);
    restore_env("XDG_CONFIG_HOME", old_xcfg);
    restore_env("XDG_DATA_HOME", old_xdat);

    // 2. ensure_dir_recursive: empty path & collision with an existing regular file MUST return false (M13)
    EXPECT_FALSE(ensure_dir_recursive(""));
    const std::string base_tmp = "/tmp/flypy_plat_ut_" + std::to_string(static_cast<long>(::getpid()));
    const std::string nested_dir = base_tmp + "/a/b";
    EXPECT_TRUE(ensure_dir_recursive(nested_dir));
    EXPECT_TRUE(ensure_dir_recursive(nested_dir)); // Idempotent on existing directory

    const std::string reg_file = base_tmp + "/blocker_file";
    {
        std::ofstream ofs(reg_file, std::ios::trunc);
        ofs << "file";
    }
    EXPECT_FALSE(ensure_dir_recursive(reg_file));
    EXPECT_FALSE(ensure_dir_recursive(reg_file + "/subdir"));

    ::unlink(reg_file.c_str());
    ::rmdir((base_tmp + "/a/b").c_str());
    ::rmdir((base_tmp + "/a").c_str());
    ::rmdir(base_tmp.c_str());

    // 3. resolve_host_nosudo: localhost, IPv4/IPv6 literals, bracketed IPv6, and unresolvable host
    EXPECT_TRUE(resolve_host_nosudo("").has_value());
    const auto lh = resolve_host_nosudo("localhost");
    ASSERT_TRUE(lh.has_value());
    EXPECT_FALSE(lh->empty());

    const auto v4 = resolve_host_nosudo("127.0.0.1");
    ASSERT_TRUE(v4.has_value());
    ASSERT_EQ(v4->size(), 1u);
    EXPECT_FALSE((*v4)[0].is_ipv6);
    EXPECT_EQ((*v4)[0].addr_bytes[0], 127u);
    EXPECT_EQ((*v4)[0].addr_bytes[3], 1u);

    const auto v6 = resolve_host_nosudo("[::1]");
    ASSERT_TRUE(v6.has_value());
    ASSERT_EQ(v6->size(), 1u);
    EXPECT_TRUE((*v6)[0].is_ipv6);
    EXPECT_EQ((*v6)[0].addr_bytes[15], 1u);

    EXPECT_FALSE(resolve_host_nosudo("nonexistent.invalid.flypy-test").has_value());
    EXPECT_FALSE(get_local_nodename().empty());

    // 4. Unaligned read_le / read_be / write_le / write_be round-trips (UBSan alignment verification)
    std::array<std::uint8_t, 32> unaligned_buf{};
    write_le<std::uint16_t>(unaligned_buf.data() + 1, 0x1234u);
    write_be<std::uint16_t>(unaligned_buf.data() + 3, 0x1234u);
    write_le<std::uint32_t>(unaligned_buf.data() + 5, 0x89ABCDEFu);
    write_be<std::uint32_t>(unaligned_buf.data() + 9, 0x89ABCDEFu);
    write_le<std::uint64_t>(unaligned_buf.data() + 13, 0x0123456789ABCDEFULL);
    write_be<std::uint64_t>(unaligned_buf.data() + 21, 0x0123456789ABCDEFULL);

    EXPECT_EQ(read_le<std::uint16_t>(unaligned_buf.data() + 1), 0x1234u);
    EXPECT_EQ(read_be<std::uint16_t>(unaligned_buf.data() + 3), 0x1234u);
    EXPECT_EQ(unaligned_buf[1], 0x34u);
    EXPECT_EQ(unaligned_buf[3], 0x12u);
    EXPECT_EQ(read_le<std::uint32_t>(unaligned_buf.data() + 5), 0x89ABCDEFu);
    EXPECT_EQ(read_be<std::uint32_t>(unaligned_buf.data() + 9), 0x89ABCDEFu);
    EXPECT_EQ(read_le<std::uint64_t>(unaligned_buf.data() + 13), 0x0123456789ABCDEFULL);
    EXPECT_EQ(read_be<std::uint64_t>(unaligned_buf.data() + 21), 0x0123456789ABCDEFULL);
}
