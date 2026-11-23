#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace cxxprobe::sandbox {

inline constexpr const char* kOutputPath = "/out/result";

struct Files {
    // Inputs are exposed read-only at their absolute paths, alongside the
    // system toolchain and the selected executable. Directories should contain
    // only inputs the program may read.
    std::vector<std::filesystem::path> read_only;
    // The child writes to kOutputPath. The supervisor publishes that file to
    // this destination after the workload stops.
    std::filesystem::path output;
    bool keep_failed_output{false};
    bool toolchain{false};
};

struct Limits {
    std::size_t memory_bytes{256ULL * 1024 * 1024};
    std::chrono::milliseconds cpu{5000};
    // Positive deadline for the whole workload, including descendant I/O.
    std::chrono::milliseconds wall{10000};
    unsigned max_pids{64};
    // Logical CPUs the program may run on; empty leaves the scheduler's
    // choice. Applied before exec, so the measured program never runs
    // elsewhere. Used by `cxxprobe bench` to pin one core.
    std::vector<int> cpu_affinity;
    // Count user-space instructions and task-clock time from exec to exit.
    bool count_instructions{false};
};

struct Result {
    int exit_code{-1};
    std::size_t peak_memory_bytes{0};
    std::chrono::milliseconds cpu_time{0};
    std::chrono::milliseconds wall_time{0};
    bool wall_timed_out{false};
    // From exec to exit at nanosecond resolution, stopped when the child exits
    // rather than when its output has been drained.
    std::chrono::nanoseconds wall_time_ns{0};
    // Only with Limits::count_instructions; nullopt when the host has no such
    // counter or full scheduling coverage. Hybrid instruction counts require
    // affinity within one CPU PMU domain. Unknown/mixed placement, never-run
    // events, and multiplexed/partial counts are unavailable, never scaled.
    // Full process-tree totals additionally require inherited descendants to
    // have finished; scheduling coverage alone does not establish that.
    std::optional<std::uint64_t> instructions;
    std::optional<std::uint64_t> task_clock_ns;
    std::string stdout_data;
    std::string stderr_data;
};

// Requires child cgroup membership and writable cgroup.kill; missing support
// throws before exec. A memory-only fallback cannot guarantee descendant cleanup.
Result run(std::vector<std::string> argv, std::string_view stdin_data, const Limits& limits,
           const Files& files = {});

}  // namespace cxxprobe::sandbox
