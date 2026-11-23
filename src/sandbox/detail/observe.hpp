#pragma once

#include <sys/types.h>

#include <functional>

#include "cxxprobe/sandbox.hpp"

namespace cxxprobe::sandbox::detail {

struct Observer {
    std::function<void(pid_t)> before_exec;
    std::function<void()> drain;
};

Result run_observed(std::vector<std::string> argv, std::string_view stdin_data,
                    const Limits& limits, const Files& files, const Observer& observer);

}  // namespace cxxprobe::sandbox::detail
