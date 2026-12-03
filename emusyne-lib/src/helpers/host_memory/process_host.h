#pragma once
// The process host's table (services.h's host): guest code runs in place, its memory is mapped with the
// operating system's own calls, its faults go through process_faults. No timer here: the process
// runtime's (emusyne-host/process, Android and Linux arm64) is its own.
#include "services.h"

namespace host_memory {
const host &process_host();
// What the process host's code memory is: MIR's default allocation (executable pages of the
// process), a separate unit because MIR's header redefines MAP_FAILED.
MIR_code_alloc *process_code_memory();
} // namespace host_memory
