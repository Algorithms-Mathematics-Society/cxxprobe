#pragma once

#include <filesystem>
#include <string>
#include <vector>

#include "pipe_sync.hpp"

namespace cxxprobe::sandbox::detail {

struct Mount {
    std::filesystem::path path;
    bool directory;
};

// File-descriptor bundle passed into the child process.
// All fds are inherited across clone(); the child closes the ones it doesn't own.
struct ChildFds {
    int stdin_read;    // read end of stdin pipe  (child reads from here)
    int stdout_write;  // write end of stdout pipe (child writes here)
    int stderr_write;  // write end of stderr pipe (child writes here)
};

// Arguments for the child-side entry point.
struct ChildArgs {
    std::vector<std::string> argv;
    ChildFds fds;
    SyncEnd sync;                        // child's half of the sync channel
    std::string cgroup_procs_path;       // absolute path to leaf's cgroup.procs
    unsigned long cpu_limit_seconds{0};  // RLIMIT_CPU; 0 = no enforcement
    std::vector<int> cpu_affinity;       // sched_setaffinity before exec; empty = unchanged
    std::filesystem::path root;
    std::vector<Mount> inputs;
    bool use_output{false};
    bool mount_proc{true};
    int parent_sync_fd{-1};
};

// Entry point executed inside the cloned process (user + mount namespace).
// Never returns normally — calls _exit() or exec().
// Called by the orchestrator's clone() callback.
[[noreturn]] void child_main(ChildArgs args);

}  // namespace cxxprobe::sandbox::detail
