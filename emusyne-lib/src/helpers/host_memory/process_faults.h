#pragma once
// The process host's faults: one SIGSEGV/SIGBUS handler (POSIX) or vectored handler (Windows) for
// every guest's ranges, each range's handler with the one signature (services.h), the context
// converted by process_context.h. A fault outside every range, or one its handler disowns, goes on to
// whatever handled faults before (the process's previous handler, or the next vectored handler).
#include "services.h"

namespace host_memory::process_faults {
#if defined(__x86_64__) || defined(_M_X64) || defined(__aarch64__) || defined(_M_ARM64)
// Faults in [address, address + bytes) go to handler. Ranges do not overlap; up to 16.
bool add(void *address, size_t bytes, fault_handler handler, void *opaque);
#endif
// The range that starts at address goes; with the last, the previous handlers are back.
void remove(void *address);
} // namespace host_memory::process_faults
