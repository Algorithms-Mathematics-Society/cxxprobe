#pragma once

#include <sys/types.h>

namespace cxxprobe::sandbox::detail {

// Write uid_map and gid_map for a child that was cloned with CLONE_NEWUSER.
// Maps uid/gid 65534 inside the namespace to the caller's real uid/gid outside,
// or to host 65534 when the caller is root, so the workload is never host root.
//
// Must be called by the PARENT after clone() returns, before the child
// proceeds past its synchronisation point. On Linux 3.19+, setgroups must
// be set to "deny" before gid_map is written; this is handled internally.
uid_t host_uid();
gid_t host_gid();
void write_uid_map(pid_t child_pid);
void write_gid_map(pid_t child_pid);

}  // namespace cxxprobe::sandbox::detail
