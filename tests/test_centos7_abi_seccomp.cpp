#include "test_framework.hpp"

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <string>
#include <sys/prctl.h>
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
        //   1. Validate arch == AUDIT_ARCH_X86_64
        //   2. Load syscall nr
        //   3. If nr == 59 (__NR_execve), ALLOW
        //   4. If nr >= 314 (all post-Linux-3.10 syscalls: rseq, getrandom, statx, clone3,
        //      openat2, close_range, faccessat2, fchmodat2, memfd_create, etc.), return ERRNO(ENOSYS)!
        //   5. Otherwise ALLOW
        struct sock_filter filter[] = {
            BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, arch)),
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, AUDIT_ARCH_X86_64, 1, 0),
            BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_KILL_PROCESS),

            BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, nr)),
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 59 /* __NR_execve */, 2, 0),
            BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, 314, 0, 1),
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
    {
        const auto [rc, out] = exec_under_centos7_linux310_seccomp(
            {"shell", "--no-status-bar", "--", "/bin/echo", "CENTOS7_PTY_310_OK"});
        ASSERT_EQ(rc, 0);
        EXPECT_NE(out.find("CENTOS7_PTY_310_OK"), std::string::npos);
    }
}
