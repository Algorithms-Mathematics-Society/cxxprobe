#include "cxxprobe/compile.hpp"

#include <algorithm>
#include <array>
#include <filesystem>
#include <stdexcept>
#include <string_view>

namespace cxxprobe::compile {

cxxprobe::sandbox::Limits default_compile_limits() {
    cxxprobe::sandbox::Limits limits;
    limits.memory_bytes = 2ULL * 1024 * 1024 * 1024;  // 2 GiB
    limits.cpu = std::chrono::milliseconds{60000};
    limits.wall = std::chrono::milliseconds{90000};
    limits.max_pids = 32;
    return limits;
}

namespace {

namespace fs = std::filesystem;

fs::path resolve(const Request& req, const fs::path& p) {
    if (p.is_absolute()) {
        return p.lexically_normal();
    }
    const fs::path base = req.working_dir.empty() ? fs::current_path() : req.working_dir;
    return fs::absolute(base / p).lexically_normal();
}

bool beneath(const fs::path& path, const fs::path& parent) {
    return !parent.empty() && std::ranges::mismatch(parent, path).in1 == parent.end();
}

void append_flags(const Request& req, const std::vector<std::string>& flags,
                  std::vector<std::string>& argv, std::vector<fs::path>& inputs) {
    for (std::size_t index = 0; index < flags.size(); ++index) {
        const std::string_view flag{flags[index]};
        constexpr std::array<std::string_view, 7> options{
            "-idirafter", "-isystem", "-iquote", "-imacros", "-include", "-I", "-L",
        };
        const auto* const option = std::ranges::find_if(options, [flag](std::string_view name) {
            return flag.starts_with(name) &&
                   (flag.size() == name.size() || flag[name.size()] != '-');
        });
        // Preserve other flags from the trusted problem/compiler configuration.
        if (option == options.end()) {
            argv.push_back(flags[index]);
            continue;
        }
        const std::string_view name{*option};
        auto value = flag.substr(name.size());
        if (value.empty()) {
            argv.push_back(flags[index]);
            if (index + 1 == flags.size()) {
                throw std::invalid_argument{"compiler path option requires an argument"};
            }
            value = flags[++index];
        }
        const auto path = resolve(req, value);
        const bool exists = fs::exists(path);
        if (exists && !beneath(path, req.candidate_root)) {
            inputs.push_back(path);
        }
        const auto argument = (name == "-include" || name == "-imacros") && !exists
                                  ? std::string{value}
                                  : path.string();
        if (flag == name) {
            argv.push_back(argument);
        } else {
            argv.push_back(std::string{name} + argument);
        }
    }
}

void strip_prefix(std::string& diagnostics, const fs::path& dir) {
    if (dir.empty() || dir == dir.root_path()) {
        return;
    }
    const auto prefix = (dir / "").string();
    for (auto at = diagnostics.find(prefix); at != std::string::npos;
         at = diagnostics.find(prefix, at)) {
        diagnostics.erase(at, prefix.size());
    }
}

}  // namespace

Result compile(const Request& req, const cxxprobe::sandbox::Limits& compile_limits) {
    Result result;
    std::vector<fs::path> source_dirs{req.candidate_root};
    try {
        std::vector<std::string> argv{req.cxx, "-std=" + req.std_flag};
        auto inputs = req.additional_inputs;
        append_flags(req, req.flags, argv, inputs);
        append_flags(req, req.extra_flags, argv, inputs);
        for (const auto& input : inputs) {
            if (!beneath(input, req.candidate_root) && fs::is_regular_file(input)) {
                source_dirs.push_back(input.parent_path());
            }
        }
        for (const auto& source : req.sources) {
            const auto path = resolve(req, source);
            if (fs::is_regular_file(path)) {
                inputs.push_back(path);
            }
            argv.push_back(path.string());
            if (!beneath(path, req.candidate_root)) {
                source_dirs.push_back(path.parent_path());
            }
        }
        for (const auto& dir : source_dirs) {
            if (!dir.empty() && dir != dir.root_path()) {
                argv.push_back("-ffile-prefix-map=" + (dir / "").string() + "=");
            }
        }
        argv.insert(argv.end(), {"-o", cxxprobe::sandbox::kOutputPath});
        const auto destination = resolve(req, req.output_binary);
        cxxprobe::sandbox::Result sres = cxxprobe::sandbox::run(
            std::move(argv), "", compile_limits,
            {.read_only = std::move(inputs), .output = destination, .toolchain = true});
        result.exit_code = sres.exit_code;
        result.diagnostics = sres.stdout_data + sres.stderr_data;
        result.cpu_time = sres.cpu_time;
        result.wall_time = sres.wall_time;
        result.sandbox_timed_out = sres.wall_timed_out;
        result.ok = (sres.exit_code == 0);
    } catch (const std::exception& ex) {
        result.ok = false;
        result.diagnostics = ex.what();
    }
    for (const auto& dir : source_dirs) {
        strip_prefix(result.diagnostics, dir);
    }
    return result;
}

}  // namespace cxxprobe::compile
