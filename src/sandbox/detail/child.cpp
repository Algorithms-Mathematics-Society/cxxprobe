#include "child.hpp"

#include <fcntl.h>
#include <linux/audit.h>
#include <linux/capability.h>
#include <linux/filter.h>
#include <linux/mount.h>
#include <linux/seccomp.h>
#include <sched.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <climits>
#include <csignal>
#include <cstddef>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

#include "pipe_sync.hpp"

namespace cxxprobe::sandbox::detail {

namespace {

namespace fs = std::filesystem;

// The sandbox setup talks directly to the Linux kernel.
// NOLINTBEGIN(cppcoreguidelines-pro-type-vararg,cppcoreguidelines-pro-type-reinterpret-cast)
void check(int result) {
    if (result < 0) {
        throw std::system_error{errno, std::generic_category()};
    }
}

void bind_mount(const fs::path& root, const fs::path& from, const fs::path& to, bool directory,
                unsigned long attributes) {
    const auto destination = root / to.relative_path();
    if (directory) {
        fs::create_directories(destination);
    } else {
        fs::create_directories(destination.parent_path());
        const int fd = ::open(destination.c_str(), O_WRONLY | O_CREAT | O_CLOEXEC, 0600);
        check(fd);
        ::close(fd);
    }
    check(::mount(from.c_str(), destination.c_str(), nullptr, MS_BIND, nullptr));
    mount_attr attr{};
    attr.attr_set = attributes;
    check(static_cast<int>(
        ::syscall(SYS_mount_setattr, AT_FDCWD, destination.c_str(), 0, &attr, sizeof(attr))));
}

void prepare_root(const ChildArgs& args) {
    check(::mount(nullptr, "/", nullptr, MS_REC | MS_PRIVATE, nullptr));
    check(::mount("tmpfs", args.root.c_str(), "tmpfs", MS_NOSUID | MS_NODEV, "mode=0755"));
    fs::create_directory(args.root / "tmp");
    fs::create_directory(args.root / ".oldroot");
    check(::mount("tmpfs", (args.root / "tmp").c_str(), "tmpfs", MS_NOSUID | MS_NODEV | MS_NOEXEC,
                  "mode=1777,size=128m"));
    if (args.mount_proc) {
        const auto proc = args.root / "proc";
        fs::create_directory(proc);
        check(::mount("proc", proc.c_str(), "proc", MS_RDONLY | MS_NOSUID | MS_NODEV | MS_NOEXEC,
                      "hidepid=4,subset=pid"));
    }
    for (const auto* device : {"/dev/null", "/dev/zero", "/dev/urandom"}) {
        bind_mount(args.root, device, device, false, MOUNT_ATTR_NOSUID | MOUNT_ATTR_NOEXEC);
    }
    for (const auto& input : args.inputs) {
        bind_mount(args.root, input.path, input.path, input.directory,
                   MOUNT_ATTR_RDONLY | MOUNT_ATTR_NOSUID | MOUNT_ATTR_NODEV);
    }
    if (args.use_output) {
        const auto output = args.root / "out";
        fs::create_directory(output);
        check(::mount("tmpfs", output.c_str(), "tmpfs", MS_NOSUID | MS_NODEV | MS_NOEXEC,
                      "mode=0700,size=64m,nr_inodes=4096"));
    }

    check(::chdir(args.root.c_str()));
    check(static_cast<int>(::syscall(SYS_pivot_root, ".", ".oldroot")));
    check(::chdir("/"));
    check(::umount2("/.oldroot", MNT_DETACH));
    check(::rmdir("/.oldroot"));
    check(::mount(nullptr, "/", nullptr, MS_REMOUNT | MS_RDONLY | MS_NOSUID | MS_NODEV, nullptr));
    check(::chdir("/tmp"));
}

void join_cgroup(const ChildArgs& args) {
    const int fd = ::open(args.cgroup_procs_path.c_str(), O_WRONLY | O_CLOEXEC);
    check(fd);
    // Zero refers to this task even before the new PID namespace has /proc.
    const ssize_t written = ::write(fd, "0", 1);
    const int error = written < 0 ? errno : EIO;
    ::close(fd);
    if (written != 1) {
        throw std::system_error{error, std::generic_category()};
    }
}

void redirect_fd(int source, int target) {
    if (source == target) {
        check(::fcntl(target, F_SETFD, 0));
    } else {
        check(::dup2(source, target));
    }
}

void set_hard_limit(decltype(RLIMIT_CPU) resource, rlim_t maximum) {
    const struct rlimit limit {
        .rlim_cur = maximum, .rlim_max = maximum,
    };
    check(::setrlimit(resource, &limit));
}

void drop_privileges() {
    check(::prctl(PR_SET_NO_NEW_PRIVS, 1L, 0L, 0L, 0L));
    check(::prctl(PR_SET_DUMPABLE, 0L, 0L, 0L, 0L));
    __user_cap_header_struct header{.version = _LINUX_CAPABILITY_VERSION_3, .pid = 0};
    std::array<__user_cap_data_struct, 2> caps{};
    check(static_cast<int>(::syscall(SYS_capset, &header, caps.data())));
}

void install_syscall_filter() {
#ifdef __x86_64__
    constexpr unsigned native_arch = AUDIT_ARCH_X86_64;
#elifdef __aarch64__
    constexpr unsigned native_arch = AUDIT_ARCH_AARCH64;
#else
#error Unsupported sandbox seccomp architecture
#endif
    constexpr unsigned denied = SECCOMP_RET_ERRNO | EPERM;
    constexpr unsigned namespace_flags = CLONE_NEWUSER | CLONE_NEWNS | CLONE_NEWPID | CLONE_NEWNET |
                                         CLONE_NEWIPC | CLONE_NEWUTS | CLONE_NEWCGROUP;
    // Permit ordinary process/thread creation, and signal ENOSYS so glibc
    // uses clone instead of clone3's pointer argument for which BPF can't check flags.
    auto rules = std::to_array<sock_filter>({
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(seccomp_data, arch)),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, native_arch, 1, 0),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_KILL_PROCESS),
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(seccomp_data, nr)),
        BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, 0x40000000U, 0, 1),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_KILL_PROCESS),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_clone3, 0, 1),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | ENOSYS),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_unshare, 0, 1),
        BPF_STMT(BPF_RET | BPF_K, denied),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_setns, 0, 1),
        BPF_STMT(BPF_RET | BPF_K, denied),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_socket, 0, 1),
        BPF_STMT(BPF_RET | BPF_K, denied),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_io_uring_setup, 0, 1),
        BPF_STMT(BPF_RET | BPF_K, denied),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_clone, 0, 3),
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(seccomp_data, args)),
        BPF_JUMP(BPF_JMP | BPF_JSET | BPF_K, namespace_flags, 0, 1),
        BPF_STMT(BPF_RET | BPF_K, denied),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
    });
    sock_fprog filter{.len = static_cast<unsigned short>(rules.size()), .filter = rules.data()};
    check(::prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &filter));
}

[[noreturn]] void exec_workload(ChildArgs& args) {
    args.sync.send(SyncMsg::MapsAck);
    if (args.sync.recv() != SyncMsg::ExecNow) {
        ::_exit(1);
    }
    std::vector<char*> argv;
    argv.reserve(args.argv.size() + 1);
    for (auto& arg : args.argv) {
        argv.push_back(arg.data());
    }
    argv.push_back(nullptr);
    std::array<char, sizeof("PATH=/usr/bin:/bin")> path{"PATH=/usr/bin:/bin"};
    std::array<char, sizeof("TMPDIR=/tmp")> temp{"TMPDIR=/tmp"};
    std::array<char, sizeof("LC_ALL=C")> locale{"LC_ALL=C"};
    std::array<char*, 4> environment{path.data(), temp.data(), locale.data(), nullptr};
    ::execve(argv.front(), argv.data(), environment.data());
    const char* error = std::strerror(errno);
    (void)::write(STDERR_FILENO, error, std::strlen(error));
    ::_exit(127);
}

[[noreturn]] void supervise(ChildArgs& args) {
    const pid_t leader = ::fork();
    check(leader);
    if (leader == 0) {
        exec_workload(args);
    }
    ::close(STDIN_FILENO);
    ::close(STDOUT_FILENO);
    ::close(STDERR_FILENO);
    int status = 0;
    for (;;) {
        const pid_t ended = ::waitpid(-1, &status, 0);
        if (ended == leader) {
            args.sync.send(SyncMsg::WorkloadExited, status);
        } else if (ended < 0 && errno != EINTR) {
            if (errno == ECHILD) {
                ::_exit(0);
            }
            check(ended);
        }
    }
}
// NOLINTEND(cppcoreguidelines-pro-type-vararg,cppcoreguidelines-pro-type-reinterpret-cast)

}  // namespace

[[noreturn]] void child_main(ChildArgs args) {
    try {
        if (args.parent_sync_fd >= 0) {
            ::close(args.parent_sync_fd);
        }
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg)
        check(::prctl(PR_SET_PDEATHSIG, SIGKILL));
        if (args.sync.recv() != SyncMsg::MapsWritten) {
            ::_exit(1);
        }
        struct sigaction child_exit {};
        child_exit.sa_handler = SIG_DFL;
        check(::sigemptyset(&child_exit.sa_mask));
        check(::sigaction(SIGCHLD, &child_exit, nullptr));
        join_cgroup(args);
        // The maps translate ids but never change ours: under a root launcher we
        // are still host 0, unmapped here (EOVERFLOW on file ops). Become ns
        // 65534, host 65534 then; a no-op for an unprivileged launcher. The ns
        // has no uid 0, so this keeps the namespace capabilities setup needs.
        check(::setresgid(65534, 65534, 65534));
        check(::setresuid(65534, 65534, 65534));
        if (args.cpu_limit_seconds > 0) {
            set_hard_limit(RLIMIT_CPU, static_cast<rlim_t>(args.cpu_limit_seconds));
        }
        set_hard_limit(RLIMIT_CORE, 0);
        constexpr rlim_t max_file_size = 64ULL * 1024 * 1024;
        set_hard_limit(RLIMIT_FSIZE, max_file_size);

        if (!args.cpu_affinity.empty()) {
            cpu_set_t set;
            CPU_ZERO(&set);
            for (int cpu : args.cpu_affinity) {
                CPU_SET(cpu, &set);
            }
            check(::sched_setaffinity(0, sizeof(set), &set));
        }
        check(::sethostname("cxxprobe", sizeof("cxxprobe") - 1));
        prepare_root(args);
        if (args.use_output) {
            // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg)
            const int output = ::open("/out", O_PATH | O_DIRECTORY | O_CLOEXEC);
            check(output);
            args.sync.send(SyncMsg::OutputReady, 0, output);
            ::close(output);
        }
        redirect_fd(args.fds.stdin_read, STDIN_FILENO);
        redirect_fd(args.fds.stdout_write, STDOUT_FILENO);
        redirect_fd(args.fds.stderr_write, STDERR_FILENO);

        const auto sync_fd = static_cast<unsigned>(args.sync.fd());
        // Retain only standard I/O and the CLOEXEC control channel.
        // NOLINTBEGIN(cppcoreguidelines-pro-type-vararg)
        if (sync_fd > 3U) {
            check(static_cast<int>(::syscall(SYS_close_range, 3U, sync_fd - 1, 0U)));
        }
        check(static_cast<int>(::syscall(SYS_close_range, sync_fd + 1, UINT_MAX, 0U)));
        // NOLINTEND(cppcoreguidelines-pro-type-vararg)

        drop_privileges();
        install_syscall_filter();
        supervise(args);
    } catch (const std::system_error& error) {
        try {
            args.sync.send(SyncMsg::Error, error.code().value());
        } catch (...) {
        }
    } catch (...) {
        try {
            args.sync.send(SyncMsg::Error, EIO);
        } catch (...) {
        }
    }
    ::_exit(1);
}

}  // namespace cxxprobe::sandbox::detail
