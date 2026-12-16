#pragma once
#include <cstddef>
#include <cstdint>

// Where process memory is in the VM. The runtime runs at the process's own addresses, which reach 1 TB, while a Mac's
// guest-physical space may be 64 GB (a base M1's 36 bits), so the stage-1 tables take each 2 MB of the process to a
// place of its own, given out from the bottom up as memory is mapped into the VM. One layout for every Mac.
namespace el1::physical_memory {
inline constexpr unsigned address_bits = 36;
inline constexpr uint64_t limit = 1ull << address_bits;
inline constexpr uint64_t chunk = 2ull << 20;
// The process addresses that can have a place.
inline constexpr uint64_t process_limit = 1ull << 40;
// The first chunk is never given out or backed. An address with no place yet is there: a touch leaves the VM as a
// stage-2 abort, and the host maps what it touched or says what it was.
inline constexpr uint64_t nowhere = 0;

// The address in the VM, below `chunk` where it has no place.
uint64_t of(uint64_t address);
// Every chunk of the range has a place after this; false when the VM's space is used up.
bool place(uint64_t address, size_t bytes);
// How much of the range from `address` on is at consecutive places.
size_t run(uint64_t address, size_t bytes);
// A range with no process address (the guest machines' memory): 0 when the space is used up.
uint64_t take(uint64_t bytes);
uint64_t used_bytes();
// The VM is gone.
void reset();
}
