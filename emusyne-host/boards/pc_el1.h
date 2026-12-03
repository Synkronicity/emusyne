#pragma once
namespace el1 {
bool prepare_pc_memory();
bool install_pc_memory();
void remove_pc_memory();
}

namespace PC { struct core; }
namespace el1 {
bool install_pc_dynamic(PC::core *pc);
bool register_pc_media(PC::core &pc);
}

namespace XBOX { struct core; }
namespace el1 {
bool install_xbox_dynamic(XBOX::core *xbox);
bool register_xbox_media(XBOX::core &xbox);
}

#include <cstddef>
#include <cstdint>
#include "../../emusyne-lib/src/helpers/host_memory/fault_contexts.h"
namespace el1 {
// The host's own: x86-64 under WHP and KVM, AArch64 under HVF.
#if defined(__x86_64__)
using cpu_fault_context = host_memory::x86_64_fault_context;
#else
using cpu_fault_context = host_memory::aarch64_fault_context;
#endif
bool prepare_cpu_memory();
void *reserve_resident_window(size_t bytes);
using cpu_fault_handler = bool (*)(void *opaque, uint64_t address, cpu_fault_context &context);
bool install_cpu_faults(cpu_fault_handler handler, void *opaque);
}
