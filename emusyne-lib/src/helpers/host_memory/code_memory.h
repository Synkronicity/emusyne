#pragma once
// Code put where guest code runs through a host's code memory (services.h's host::code_memory, a MIR
// allocator): mapped, written and made executable. Its own unit, as MIR's header redefines MAP_FAILED.
#include <cstddef>

struct MIR_code_alloc;

namespace host_memory {
void *map_code(MIR_code_alloc *allocator, size_t bytes);
// Writable, the bytes copied in, then executable (the instruction cache made to agree).
bool write_code(MIR_code_alloc *allocator, void *at, const void *code, size_t bytes);
} // namespace host_memory
