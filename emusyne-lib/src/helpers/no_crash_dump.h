#pragma once
#if defined(__linux__) && !defined(__ANDROID__)
#include <sys/resource.h>
#endif

namespace jsm {
// From here on a crash of this process leaves no dump of its memory, for a machine whose memory holds its console's keys: they lie
// in its RAM, its boot ROM's, the flash image, the buffers the files were read into and the registers, too many places to mark one
// by one. Linux: a core limit of 1. A limit of 0 keeps a dump off the disk alone: where the kernel hands crashes to a program
// (core_pattern with a pipe: systemd-coredump; SteamOS's log submitter, which keeps the threads' stacks to send) it does so
// whatever the limit, but for exactly 1 (the kernel's do_coredump), which it refuses. Elsewhere nothing: no dump by default.
inline void no_crash_dump() {
#if defined(__linux__) && !defined(__ANDROID__)
    rlimit limit{};
    if (getrlimit(RLIMIT_CORE, &limit)) return;
    limit.rlim_cur = 1;
    static_cast<void>(setrlimit(RLIMIT_CORE, &limit)); // (refused where the hard limit is 0)
#endif
}
} // namespace jsm
