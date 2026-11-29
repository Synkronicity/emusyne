#pragma once
#include "helpers/int.h"

u64 host_physical_memory();
bool too_large_to_load(u64 bytes);
// Quarters of this computer's memory (the Render Inspector's history), 1 GiB a quarter when that is not known.
u64 host_memory_quarters(u32 quarters);

// Memory another allocation can have without the system swapping: on Windows what is free both of RAM and of
// what it lets programs commit, which a copy of a disc can exhaust with RAM to spare; on Linux what it counts
// as available. macOS has neither figure: half of RAM less `held`, and nothing while it warns of pressure.
u64 host_spare_memory(u64 held);
// What a copy kept for speed leaves free of that.
u64 host_memory_margin();
