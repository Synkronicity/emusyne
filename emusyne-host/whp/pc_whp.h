#pragma once
#include <cstddef>
#include <cstdint>
#include "../../emusyne-lib/src/helpers/host_memory/fault_contexts.h"
namespace PC { struct core; }
namespace XBOX { struct core; }
namespace whp {
using fault_context = host_memory::x86_64_fault_context;
bool prepare_cpu_memory();
void *reserve_resident_window(size_t bytes);
using cpu_fault_handler = bool (*)(void *opaque, uint64_t address, fault_context &context);
bool install_cpu_faults(cpu_fault_handler handler, void *opaque);
bool prepare_pc_memory();
bool install_pc_memory();
bool register_pc_media(PC::core &);
bool register_xbox_media(XBOX::core &);
bool install_pc_dynamic(PC::core *);
bool install_xbox_dynamic(XBOX::core *);
void remove_pc_memory();
}
