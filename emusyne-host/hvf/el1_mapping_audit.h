#pragma once
#if defined(__APPLE__) && defined(__aarch64__)
#include <Hypervisor/Hypervisor.h>
#include <cstddef>
#include <cstdint>

namespace el1::mapping_audit {
bool begin();
bool inventory();
bool inventory_safe_for_vm();
bool before_run();
#ifdef EL1_MAPPING_JOURNAL_DIAGNOSTICS
bool checkpoint(const char *event);
bool record(const char *kind, uint64_t host, uint64_t ipa, size_t bytes, uint64_t flags);
#endif
// The VM has the range of process memory, the memory itself and not a copy of it.
bool shared_process_range(uint64_t address, size_t bytes, bool writable);
// Every byte of the range of process memory has a stage-2 binding with at least these permissions, whatever its backing.
bool bound(uint64_t address, size_t bytes, hv_memory_flags_t needed);
// The VM destroyed: its stage-2 bindings go.
void reset();
// Memory left the process: the memory, or a copy of it, leaves the VM. From any thread. Returns the bytes unmapped.
size_t unmap_process_memory(uint64_t address, size_t bytes);
// Host memory at a guest-physical address. `address`: the process address the runtime has it at (its own, or the one
// it is a copy of), no_address for a guest machine's memory, which has windows of its own.
inline constexpr uint64_t no_address = ~0ull;
hv_return_t map(void *host, uint64_t address, uint64_t ipa, size_t bytes, hv_memory_flags_t flags,
                const char *purpose, bool *policy_rejected = nullptr);
}
#endif
