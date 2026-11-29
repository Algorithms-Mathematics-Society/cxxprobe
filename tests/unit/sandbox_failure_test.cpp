#include <gtest/gtest.h>

#include <string>
#include <vector>

#include "cxxprobe/compile.hpp"
#include "judge/project_link.hpp"

namespace {

bool contains(const std::string& text, const std::string& needle) {
    return text.find(needle) != std::string::npos;
}

}  // namespace

TEST(SandboxFailure, CgroupMigrationEpermExplainsCommonAncestorRule) {
    const auto msg = cxxprobe::compile::describe_sandbox_error(
        "SyncEnd::recv: peer reported error: Permission denied");
    EXPECT_TRUE(contains(msg, "the compiler never ran"));
    EXPECT_TRUE(contains(msg, "not a compile failure"));
    EXPECT_TRUE(contains(msg, "peer reported error: Permission denied"));
    EXPECT_TRUE(contains(msg, "common ancestor"));
    EXPECT_TRUE(contains(msg, "/sys/fs/cgroup/cxxprobe"));
    EXPECT_TRUE(contains(msg, "getting-started.mdx"));
}

TEST(SandboxFailure, MissingCgroupRootPointsAtDelegation) {
    const auto msg = cxxprobe::compile::describe_sandbox_error(
        "create cgroup root /sys/fs/cgroup/cxxprobe: Permission denied");
    EXPECT_TRUE(contains(msg, "delegation"));
    EXPECT_FALSE(contains(msg, "common ancestor"));
}

TEST(SandboxFailure, UserNamespaceFailureIsNamed) {
    const auto msg = cxxprobe::compile::describe_sandbox_error("clone: Operation not permitted");
    EXPECT_TRUE(contains(msg, "user namespaces"));
}

TEST(SandboxFailure, BuildFailureSaysRunNotCompileOnlyForSandboxErrors) {
    using cxxprobe::judge::IntegrationPart;
    const std::vector<std::string> failed{"1", "2"};
    std::vector<IntegrationPart> parts(2);
    parts[0].label = "1";
    parts[1].label = "2";
    parts[0].diagnostics = "error: expected ';'";
    EXPECT_EQ(cxxprobe::judge::detail::build_failure_message(parts, failed),
              "part(s) '1', '2' failed to compile");

    parts[0].sandbox_error = true;
    parts[0].diagnostics = cxxprobe::compile::describe_sandbox_error(
        "SyncEnd::recv: peer reported error: Permission denied");
    const auto msg = cxxprobe::judge::detail::build_failure_message(parts, failed);
    EXPECT_FALSE(contains(msg, "failed to compile"));
    EXPECT_TRUE(contains(msg, "because the sandbox failed"));
    EXPECT_TRUE(contains(msg, "common ancestor"));
}
