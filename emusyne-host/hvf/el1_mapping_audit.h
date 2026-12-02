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
bool shared_identity_range(uint64_t address, size_t bytes, bool writable);
// Every byte of the range has a stage-2 binding with at least these permissions, whatever its backing.
bool bound(uint64_t ipa, size_t bytes, hv_memory_flags_t needed);
// The VM destroyed: its stage-2 bindings go.
void reset();
// Memory left the process: the identity views of it (the memory, or a copy of it) leave the VM.
// From any thread. Returns the bytes unmapped.
size_t unmap_identity(uint64_t address, size_t bytes);
hv_return_t map(void *host, uint64_t ipa, size_t bytes, hv_memory_flags_t flags,
                const char *purpose, bool *policy_rejected = nullptr);
}
#endif
