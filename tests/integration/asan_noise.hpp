#pragma once

#include <sstream>
#include <string>
#include <string_view>

namespace cxxprobe::test {

// Under AddressSanitizer the sandbox supervisor (PID 1 of its namespace, on a
// clone() stack ASan does not know) prints a known-benign warning to the CLI's
// stderr. Tests that merge stderr into output they parse as JSON drop exactly
// those three lines; every other line, including real ASan errors, is kept.
inline std::string strip_asan_stack_warning(const std::string& text) {
    constexpr std::string_view kWarning =
        "WARNING: ASan is ignoring requested __asan_handle_no_return";
    constexpr std::string_view kFollowA = "False positive error reports may follow";
    constexpr std::string_view kFollowB =
        "For details see https://github.com/google/sanitizers/issues/189";
    std::istringstream in{text};
    std::string kept;
    std::string line;
    int follow = 0;
    while (std::getline(in, line)) {
        if (line.starts_with("==") && line.find(kWarning) != std::string::npos) {
            follow = 2;
            continue;
        }
        if (follow > 0 && (line == kFollowA || line == kFollowB)) {
            --follow;
            continue;
        }
        follow = 0;
        kept += line;
        if (!in.eof()) {
            kept += '\n';
        }
    }
    return kept;
}

}  // namespace cxxprobe::test
