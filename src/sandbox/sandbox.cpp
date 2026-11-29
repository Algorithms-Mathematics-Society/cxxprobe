#include "cxxprobe/sandbox.hpp"

#include <fcntl.h>
#include <poll.h>
#include <sched.h>
#include <sys/sendfile.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstring>
#include <filesystem>
#include <format>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "detail/cgroup.hpp"
#include "detail/cgroup_population.hpp"
#include "detail/child.hpp"
#include "detail/observe.hpp"
#include "detail/perf_counter.hpp"
#include "detail/pipe_io.hpp"
#include "detail/pipe_sync.hpp"
#include "detail/uidmap.hpp"

namespace cxxprobe::sandbox {

namespace {

namespace fs = std::filesystem;

class SandboxRoot {
public:
    SandboxRoot() {
        std::string pattern{"/tmp/cxxprobe-root-XXXXXX"};
        if (::mkdtemp(pattern.data()) == nullptr) {
            throw std::runtime_error{
                std::format("sandbox: cannot stage root: {}", std::strerror(errno))};
        }
        path = pattern;
        // The workload's host identity must traverse this mount point.
        if (::getuid() == 0 && ::chown(path.c_str(), detail::host_uid(), detail::host_gid()) != 0) {
            throw std::runtime_error{
                std::format("sandbox: cannot stage root: {}", std::strerror(errno))};
        }
    }

    ~SandboxRoot() {
        std::error_code ignored;
        fs::remove(path, ignored);
    }
    SandboxRoot(const SandboxRoot&) = delete;
    SandboxRoot& operator=(const SandboxRoot&) = delete;
    SandboxRoot(SandboxRoot&&) = delete;
    SandboxRoot& operator=(SandboxRoot&&) = delete;

    fs::path path;
};

bool beneath(const fs::path& path, const fs::path& parent) {
    return std::ranges::mismatch(parent, path).in1 == parent.end();
}

fs::path exec_path(std::string_view command) {
    const fs::path path{command};
    if (path.has_parent_path()) {
        return fs::absolute(path).lexically_normal();
    }
    const auto system = fs::path{"/usr/bin"} / path;
    return fs::exists(system) ? system : fs::path{"/bin"} / path;
}

void add_other_access(const fs::path& path) {
    struct stat info {};
    if (::lstat(path.c_str(), &info) != 0 || S_ISLNK(info.st_mode)) {
        return;
    }
    const mode_t other =
        S_IROTH | (S_ISDIR(info.st_mode) || (info.st_mode & S_IXUSR) != 0 ? S_IXOTH : 0);
    if ((info.st_mode & other) != other && ::chmod(path.c_str(), info.st_mode | other) != 0) {
        throw std::runtime_error{std::format("sandbox: cannot share {}", path.string())};
    }
}

// A root launcher runs the workload as an unprivileged host uid, so inputs it
// staged (private temp workspaces) must be readable by "other". Only paths
// under the temp directory are touched; installed paths are left alone.
void share_inputs(const std::vector<detail::Mount>& mounts) {
    const auto temp = fs::temp_directory_path();
    for (const auto& mount : mounts) {
        if (!beneath(mount.path, temp) || mount.path == temp) {
            continue;
        }
        for (auto dir = mount.path.parent_path(); dir != temp; dir = dir.parent_path()) {
            add_other_access(dir);
        }
        add_other_access(mount.path);
        if (mount.directory) {
            for (const auto& entry : fs::recursive_directory_iterator{mount.path}) {
                add_other_access(entry.path());
            }
        }
    }
}

std::vector<detail::Mount> mount_inputs(const fs::path& executable, const Files& files) {
    std::vector<detail::Mount> mounts;
    // Distribution executables, dynamic loader, compiler and standard headers.
    for (const auto* path : {"/bin", "/lib", "/lib64", "/usr/bin", "/usr/lib", "/usr/lib64"}) {
        if (fs::is_directory(path)) {
            mounts.push_back({.path = path, .directory = true});
        }
    }
    auto paths = files.read_only;
    if (files.toolchain) {
        for (const auto* path : {"/usr/include", "/usr/libexec"}) {
            if (fs::is_directory(path)) {
                paths.emplace_back(path);
            }
        }
    }
    if (fs::is_regular_file(executable)) {
        paths.push_back(executable);
    }
    for (auto& path : paths) {
        path = fs::absolute(path).lexically_normal();
        if (path.filename().empty() && path.has_relative_path()) {
            path = path.parent_path();
        }
    }
    std::ranges::sort(paths);
    for (const auto& path : paths) {
        if (path == "/" || path == "/tmp" || path == "/usr" || beneath(path, "/proc") ||
            beneath(path, "/sys") || beneath(path, "/dev") || beneath(path, "/out")) {
            throw std::invalid_argument{"sandbox: invalid input mount"};
        }
        if (std::ranges::any_of(mounts, [&](const detail::Mount& mount) {
                return path == mount.path || (mount.directory && beneath(path, mount.path));
            })) {
            continue;
        }
        const bool directory = fs::is_directory(path);
        if (!directory && !fs::is_regular_file(path)) {
            throw std::invalid_argument{"sandbox: input is not a regular file or directory"};
        }
        mounts.push_back({.path = path, .directory = directory});
    }
    return mounts;
}

// ── RAII fd ─────────────────────────────────────────────────────────────────

struct OwnedFd {
    int raw{-1};

    explicit OwnedFd(int fd) noexcept : raw{fd} {}
    ~OwnedFd() { close(); }
    void close() noexcept {
        if (raw >= 0) {
            ::close(raw);
            raw = -1;
        }
    }
    OwnedFd(const OwnedFd&) = delete;
    OwnedFd& operator=(const OwnedFd&) = delete;
    OwnedFd(OwnedFd&& other) noexcept : raw{other.raw} { other.raw = -1; }
    OwnedFd& operator=(OwnedFd&&) = delete;
};

void publish_output(const OwnedFd& directory, const fs::path& output) {
    // Open only the designated regular file after all workload processes exit.
    constexpr int flags = O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC;
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg)
    const OwnedFd input{::openat(directory.raw, "result", flags)};
    if (input.raw < 0 && errno == ENOENT) {
        return;
    }
    struct stat info {};
    if (input.raw < 0 || ::fstat(input.raw, &info) != 0 || !S_ISREG(info.st_mode)) {
        throw std::runtime_error{"sandbox: invalid output file"};
    }

    auto staged = (fs::absolute(output).parent_path() / ".cxxprobe-output-XXXXXX").string();
    const OwnedFd staged_fd{::mkstemp(staged.data())};
    if (staged_fd.raw < 0) {
        throw std::runtime_error{"sandbox: cannot stage output"};
    }
    std::error_code error;
    auto remaining = info.st_size;
    while (remaining > 0) {
        const auto copied =
            ::sendfile(staged_fd.raw, input.raw, nullptr, static_cast<std::size_t>(remaining));
        if (copied < 0 && errno == EINTR) {
            continue;
        }
        if (copied <= 0) {
            error = {copied == 0 ? EIO : errno, std::generic_category()};
            break;
        }
        remaining -= copied;
    }
    // Copy bytes only. A sandbox file must never grant host privileges.
    if (!error && (info.st_mode & S_IXUSR) != 0 && ::fchmod(staged_fd.raw, 0700) != 0) {
        error = {errno, std::generic_category()};
    }
    if (!error) {
        fs::rename(staged, output, error);
    }
    if (error) {
        std::error_code ignored;
        fs::remove(staged, ignored);
        throw std::runtime_error{"sandbox: cannot publish output: " + error.message()};
    }
}

struct PipePair {
    OwnedFd read_end;
    OwnedFd write_end;
};

PipePair make_pipe() {
    std::array<int, 2> fds{-1, -1};
    if (::pipe2(fds.data(), O_CLOEXEC) < 0) {
        throw std::runtime_error{std::format("pipe2: {}", std::strerror(errno))};
    }
    return {.read_end = OwnedFd{fds[0]}, .write_end = OwnedFd{fds[1]}};
}

// ── I/O ─────────────────────────────────────────────────────────────────────

constexpr std::size_t kMaxOutputBytes = 4ULL * 1024ULL * 1024ULL;
constexpr std::size_t kReadChunk = 4096;

void nonblocking(const OwnedFd& fd) {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg)
    const int flags = ::fcntl(fd.raw, F_GETFL);
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg)
    if (flags < 0 || ::fcntl(fd.raw, F_SETFL, flags | O_NONBLOCK) < 0) {
        throw std::runtime_error{"sandbox: cannot make pipe nonblocking"};
    }
}

// One bounded read per pump iteration: continuous output must not starve the
// wall deadline. Keep draining after reaching the capture cap.
void read_output(OwnedFd& fd, short events, std::string& output) {
    if (fd.raw < 0 || events == 0) {
        return;
    }
    std::array<char, kReadChunk> bytes{};
    const ssize_t got = ::read(fd.raw, bytes.data(), bytes.size());
    if (got > 0) {
        output.append(bytes.data(),
                      std::min(static_cast<std::size_t>(got), kMaxOutputBytes - output.size()));
    } else if (got == 0) {
        fd.close();
    } else if (errno != EINTR && errno != EAGAIN) {
        throw std::runtime_error{"sandbox: output read failed"};
    }
}

void write_input(OwnedFd& fd, short events, std::string_view data, std::size_t& sent) {
    if (fd.raw < 0 || events == 0) {
        return;
    }
    // At most Linux PIPE_BUF: nonblocking writes are all-or-EAGAIN, so
    // write_all cannot partially advance and lose our offset. It also retains
    // the existing thread-local SIGPIPE handling for early stdin closure.
    const auto chunk = data.substr(sent, kReadChunk);
    const auto written = detail::write_all(fd.raw, chunk);
    if (written.status == detail::PipeWriteStatus::complete) {
        sent += chunk.size();
    } else if (written.status == detail::PipeWriteStatus::peer_closed) {
        fd.close();
    } else if (written.error != EAGAIN && written.error != EINTR) {
        throw std::runtime_error{"sandbox: stdin write failed"};
    }
}

// ── pidfd via syscall ────────────────────────────────────────────────────────

OwnedFd open_pidfd(pid_t pid) {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg)
    int fd = static_cast<int>(::syscall(SYS_pidfd_open, pid, 0U));
    if (fd < 0) {
        throw std::runtime_error{std::format("pidfd_open: {}", std::strerror(errno))};
    }
    return OwnedFd{fd};
}

// ── Clone trampoline ─────────────────────────────────────────────────────────

int clone_entry(void* arg) {
    detail::child_main(std::move(*static_cast<detail::ChildArgs*>(arg)));
    std::unreachable();
}

// ── CPU affinity ─────────────────────────────────────────────────────────────

// The child pins itself (child.cpp); this only refuses impossible requests
// before any process exists.
void check_affinity(const std::vector<int>& cpus) {
    for (int cpu : cpus) {
        if (cpu < 0 || cpu >= CPU_SETSIZE) {
            throw std::runtime_error{std::format("cpu_affinity: no such CPU {}", cpu)};
        }
    }
}

using Clock = std::chrono::steady_clock;
constexpr auto kCleanupBudget = std::chrono::milliseconds{250};

// Every exception path kills the workload, including errors after leader exit.
// Even a child stuck in uninterruptible kernel sleep must not block the caller
// forever during stack unwinding.
struct ChildGuard {
    pid_t pid;
    const detail::CgroupLeaf& group;
    bool reaped{false};
    int status{0};

    ChildGuard(pid_t child, const detail::CgroupLeaf& cgroup) noexcept
        : pid{child}, group{cgroup} {}
    ~ChildGuard() {
        try {
            group.kill_all();
        } catch (...) {
        }
        if (!reaped) {
            ::kill(pid, SIGKILL);
            const auto deadline = Clock::now() + kCleanupBudget;
            int status = 0;
            while (Clock::now() < deadline) {
                const pid_t waited = ::waitpid(pid, &status, WNOHANG);
                if (waited == pid || (waited < 0 && errno != EINTR)) {
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds{1});
            }
        }
    }
    ChildGuard(const ChildGuard&) = delete;
    ChildGuard(ChildGuard&&) = delete;
    ChildGuard& operator=(const ChildGuard&) = delete;
    ChildGuard& operator=(ChildGuard&&) = delete;
};

struct WaitResult {
    bool timed_out{false};
    bool status_channel_closed{false};
    int wstatus{0};
    Clock::time_point exited;
    std::string stdout_data;
    std::string stderr_data;
};

void reap_ready_child(ChildGuard& child, OwnedFd& pidfd) {
    const pid_t waited = ::waitpid(child.pid, &child.status, WNOHANG);
    if (waited < 0 && errno != EINTR) {
        throw std::runtime_error{"sandbox: waitpid failed"};
    }
    if (waited == child.pid) {
        child.reaped = true;
        pidfd.close();
    }
}

void read_exit_status(WaitResult& result, ChildGuard& child, OwnedFd& pidfd,
                      const detail::SyncEnd& sync, short reaper_events, short status_events) {
    if ((status_events & (POLLIN | POLLHUP)) != 0) {
        const auto message = sync.recv(nullptr, &result.wstatus, nullptr, true);
        if (message == detail::SyncMsg::WorkloadExited) {
            result.exited = Clock::now();
        } else if (message == detail::SyncMsg::PeerClosed) {
            result.status_channel_closed = true;
        } else {
            throw std::runtime_error{"sandbox: expected workload exit status"};
        }
    }
    if ((reaper_events & POLLIN) != 0) {
        reap_ready_child(child, pidfd);
    }
    if (result.status_channel_closed && child.reaped && result.exited == Clock::time_point{}) {
        if (!WIFSIGNALED(child.status)) {
            throw std::runtime_error{"sandbox: missing workload exit status"};
        }
        // A cgroup OOM can kill the reaper before it reports the leader.
        result.wstatus = child.status;
        result.exited = Clock::now();
    }
}

void wait_for_setup_message(const detail::SyncEnd& sync) {
    pollfd wait{.fd = sync.fd(), .events = POLLIN, .revents = 0};
    constexpr int setup_timeout_ms = 5000;
    if (::poll(&wait, 1, setup_timeout_ms) <= 0) {
        throw std::runtime_error{"sandbox: setup did not finish"};
    }
}

// Keep pumping I/O and enforcing the deadline after the leader's exit status
// arrives. The namespace reaper stays alive until descendants have exited.
WaitResult wait_for_workload(ChildGuard& child, OwnedFd& pidfd, const detail::CgroupLeaf& group,
                             PipePair& input, PipePair& output, PipePair& errors,
                             const detail::SyncEnd& sync, std::string_view data,
                             Clock::time_point start, std::chrono::milliseconds wall,
                             const detail::Observer& observer) {
    const auto deadline = start + wall;
    auto cleanup_deadline = deadline + kCleanupBudget;
    WaitResult result;
    std::size_t sent = 0;
    while (true) {
        if (observer.drain) {
            observer.drain();
        }
        const auto now = Clock::now();
        if (!result.timed_out && now >= deadline) {
            result.timed_out = true;
            cleanup_deadline = now + kCleanupBudget;
            group.kill_all();
            if (!child.reaped) {
                ::kill(child.pid, SIGKILL);
            }
            input.write_end.close();
        }
        if (child.reaped && (result.timed_out || result.exited != Clock::time_point{}) &&
            output.read_end.raw < 0 && errors.read_end.raw < 0 &&
            !detail::has_live_processes(group.path())) {
            return result;
        }
        if (result.timed_out && now >= cleanup_deadline) {
            throw std::runtime_error{"sandbox: workload did not terminate within cleanup budget"};
        }
        if (sent == data.size()) {
            input.write_end.close();
        }
        const bool await_status = !result.timed_out && !result.status_channel_closed &&
                                  result.exited == Clock::time_point{};
        std::array<pollfd, 5> fds{
            {
                {.fd = pidfd.raw, .events = POLLIN, .revents = 0},
                {.fd = output.read_end.raw, .events = POLLIN, .revents = 0},
                {.fd = errors.read_end.raw, .events = POLLIN, .revents = 0},
                {.fd = input.write_end.raw, .events = POLLOUT, .revents = 0},
                {.fd = await_status ? sync.fd() : -1, .events = POLLIN, .revents = 0},
            },
        };
        const int ready = ::poll(fds.data(), fds.size(), 1);
        if (ready < 0 && errno != EINTR) {
            throw std::runtime_error{"sandbox: workload poll failed"};
        }
        read_exit_status(result, child, pidfd, sync, fds[0].revents, fds[4].revents);
        read_output(output.read_end, fds[1].revents, result.stdout_data);
        read_output(errors.read_end, fds[2].revents, result.stderr_data);
        write_input(input.write_end, fds[3].revents, data, sent);
    }
}

}  // namespace

// ── Public API ───────────────────────────────────────────────────────────────

Result detail::run_observed(std::vector<std::string> argv, std::string_view stdin_data,
                            const Limits& limits, const Files& files, const Observer& observer) {
    if (limits.wall.count() <= 0) {
        throw std::invalid_argument{"sandbox requires a positive wall limit"};
    }
    if (argv.empty() || argv.front().empty()) {
        throw std::invalid_argument{"sandbox requires an executable"};
    }
    check_affinity(limits.cpu_affinity);
    argv.front() = exec_path(argv.front()).string();
    auto mounts = mount_inputs(argv.front(), files);
    if (::getuid() == 0) {
        share_inputs(mounts);
    }
    const SandboxRoot root;

    // ── pipes ────────────────────────────────────────────────────────────
    auto stdin_pipe = make_pipe();
    auto stdout_pipe = make_pipe();
    auto stderr_pipe = make_pipe();

    // ── cgroup ────────────────────────────────────────────────────────────
    // Created BEFORE clone() so that permission failures (e.g. EACCES on the
    // cgroup root) throw here — before any child process exists — rather than
    // orphaning a cloned child that blocks forever on recv(ExecNow).
    // 100 % of one core per 100 ms period; total-time cap via wall timeout.
    constexpr std::size_t kCpuPeriodUs = 100'000;
    const unsigned process_limit =
        limits.max_pids == 0 || limits.max_pids == std::numeric_limits<unsigned>::max()
            ? limits.max_pids
            : limits.max_pids + 1;  // The namespace reaper is part of the same cgroup.
    detail::CgroupLeaf cgroup{limits.memory_bytes, kCpuPeriodUs, kCpuPeriodUs, process_limit};
    cgroup.kill_all();  // Require whole-workload kill support before creating a child.

    // ── sync channel + child args ─────────────────────────────────────────
    // Both endpoints exist before clone, and each side closes the other's copy.
    detail::SyncChannel sync;
    auto [parent_sync_pre, child_sync] = sync.split();
    parent_sync_pre.receive_credentials();

    detail::ChildArgs child_args{
        .argv = std::move(argv),
        .fds =
            detail::ChildFds{
                .stdin_read = stdin_pipe.read_end.raw,
                .stdout_write = stdout_pipe.write_end.raw,
                .stderr_write = stderr_pipe.write_end.raw,
            },
        .sync = std::move(child_sync),
        .cgroup_procs_path = (cgroup.path() / "cgroup.procs").string(),
        .cpu_limit_seconds = limits.cpu.count() > 0
                                 ? static_cast<unsigned long>((limits.cpu.count() + 999) / 1000)
                                 : 0UL,
        .cpu_affinity = limits.cpu_affinity,
        .root = root.path,
        .inputs = std::move(mounts),
        .use_output = !files.output.empty(),
        .mount_proc = !files.toolchain,
        .parent_sync_fd = parent_sync_pre.fd(),
    };

    // ── clone ─────────────────────────────────────────────────────────────
    constexpr std::size_t kStackSize = 8ULL * 1024ULL * 1024ULL;
    std::vector<char> child_stack(kStackSize);
    // Stack grows downward on x86-64; top = one-past-end of buffer.
    // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic)
    char* stack_top = child_stack.data() + kStackSize;

    // NOLINTBEGIN(cppcoreguidelines-pro-type-vararg)
    constexpr int flags = CLONE_NEWUSER | CLONE_NEWNS | CLONE_NEWPID | CLONE_NEWNET | CLONE_NEWIPC |
                          CLONE_NEWUTS | SIGCHLD;
    pid_t child_pid = ::clone(clone_entry, stack_top, flags, &child_args);
    // NOLINTEND(cppcoreguidelines-pro-type-vararg)
    if (child_pid < 0) {
        throw std::runtime_error{std::format("clone: {}", std::strerror(errno))};
    }

    ChildGuard child_guard{child_pid, cgroup};
    // Drop the parent's copy of the child endpoint, so child setup failures
    // cannot leave recv() waiting on an endpoint held by the parent itself.
    { detail::SyncEnd dying{std::move(child_args.sync)}; }
    stdin_pipe.read_end.close();
    stdout_pipe.write_end.close();
    stderr_pipe.write_end.close();

    // parent_sync_pre was built before clone() via split() — valid immediately.
    detail::SyncEnd& parent_sync = parent_sync_pre;

    // ── uid/gid maps ──────────────────────────────────────────────────────
    detail::write_uid_map(child_pid);
    detail::write_gid_map(child_pid);
    parent_sync.send(detail::SyncMsg::MapsWritten);
    wait_for_setup_message(parent_sync);
    int output_directory = -1;
    if (!files.output.empty() &&
        (parent_sync.recv(nullptr, nullptr, &output_directory) != detail::SyncMsg::OutputReady ||
         output_directory < 0)) {
        throw std::runtime_error{"sandbox: output directory was not set up"};
    }
    const OwnedFd output_dir{output_directory};
    if (output_dir.raw >= 0) {
        wait_for_setup_message(parent_sync);
    }
    pid_t workload_pid = 0;
    if (parent_sync.recv(&workload_pid) != detail::SyncMsg::MapsAck || workload_pid <= 0 ||
        workload_pid == child_pid) {
        throw std::runtime_error{"sandbox: invalid workload setup acknowledgement"};
    }
    detail::require_cgroup_member(cgroup.path(), workload_pid);

    // MapsAck confirms that child self-migration and requested affinity have
    // finished. Migration failure is a setup error before any target can exec.

    // The counters attach to the child before it execs and start at exec
    // (enable_on_exec). The child has pinned itself by now if asked to.
    std::optional<detail::PerfCounter> instructions;
    std::optional<detail::PerfCounter> task_clock;
    if (limits.count_instructions) {
        instructions.emplace(workload_pid, PERF_TYPE_HARDWARE, PERF_COUNT_HW_INSTRUCTIONS,
                             limits.cpu_affinity);
        task_clock.emplace(workload_pid, PERF_TYPE_SOFTWARE, PERF_COUNT_SW_TASK_CLOCK);
    }
    if (observer.before_exec) {
        observer.before_exec(workload_pid);
    }

    OwnedFd pidfd = open_pidfd(child_pid);
    nonblocking(stdin_pipe.write_end);
    nonblocking(stdout_pipe.read_end);
    nonblocking(stderr_pipe.read_end);
    auto wall_start = Clock::now();
    parent_sync.send(detail::SyncMsg::ExecNow);

    WaitResult wr =
        wait_for_workload(child_guard, pidfd, cgroup, stdin_pipe, stdout_pipe, stderr_pipe,
                          parent_sync, stdin_data, wall_start, limits.wall, observer);
    auto wall_end = Clock::now();

    // ── result ────────────────────────────────────────────────────────────
    detail::CgroupStats stats = cgroup.read_stats();

    Result result;
    if (WIFEXITED(wr.wstatus)) {
        result.exit_code = WEXITSTATUS(wr.wstatus);
    } else if (WIFSIGNALED(wr.wstatus)) {
        result.exit_code = -WTERMSIG(wr.wstatus);
    }
    if (wr.timed_out) {
        result.exit_code = -SIGKILL;
    }
    if (output_dir.raw >= 0 && (result.exit_code == 0 || files.keep_failed_output)) {
        publish_output(output_dir, files.output);
    }
    result.peak_memory_bytes = stats.peak_memory_bytes;
    result.cpu_time = std::chrono::duration_cast<std::chrono::milliseconds>(stats.cpu_usage);
    result.wall_time = std::chrono::duration_cast<std::chrono::milliseconds>(wall_end - wall_start);
    result.wall_timed_out = wr.timed_out;
    result.wall_time_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
        (wr.exited == Clock::time_point{} ? wall_end : wr.exited) - wall_start);
    if (instructions) {
        result.instructions = instructions->read();
    }
    if (task_clock) {
        result.task_clock_ns = task_clock->read();
    }
    result.stdout_data = std::move(wr.stdout_data);
    result.stderr_data = std::move(wr.stderr_data);
    return result;
}

Result run(std::vector<std::string> argv, std::string_view stdin_data, const Limits& limits,
           const Files& files) {
    return detail::run_observed(std::move(argv), stdin_data, limits, files, {});
}

}  // namespace cxxprobe::sandbox
