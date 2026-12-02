#include "pc_process.h"
#include "process_host.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "helpers/mir_code_allocator.h"
#include "component/cpu/x86/host_mmu/host_mmu.h"
#include "system/xbox/xbox_bus.h"

// The x86 board is x86_board.inc (its in-process section); the process host is process_host.cpp.
#define X86_BOARD_IN_PROCESS
namespace process_host {
#include "x86_board.inc"
} // namespace process_host
