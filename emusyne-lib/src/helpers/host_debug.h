#pragma once
#include <cstdint>

// EMUSYNE_HW_WATCH (#define to 1, as -DEMUSYNE_HW_WATCH=1: special debug builds for now): the host
// memory layer's maps and revokes arm and free the watchpoints on each view of watched RAM
// (PPC::host_mmu::watch), for a machine's watch switch (XBOX360_HW_WATCH). 0, the default: none of
// that is built; the watchpoints themselves (below) are there either way.
#ifndef EMUSYNE_HW_WATCH
#define EMUSYNE_HW_WATCH 0
#endif

// The host CPU's debugging help for a machine, where its host adapter has some (as cpu_workers.h:
// the adapter fills it, the machine calls it). Hardware watchpoints (el1_host.h's): a data access
// by guest code (native code, or the interpreter's own) inside a watched range of host virtual
// addresses stops before the access, the handler runs on that vCPU's thread outside the VM with
// the code's pc, the address and the direction, and the access then goes on. Null where the host
// has none (process mode; KVM and WHP so far).
struct host_debug {
    using watch_handler = void (*)(void *opaque, unsigned vcpu, uint64_t pc, uint64_t address, bool write);
    unsigned (*watchpoints)(){};
    // `bytes`: within one aligned doubleword, or a power of two from 8 at an address aligned to it.
    bool (*set_watchpoint)(unsigned slot, uint64_t address, uint64_t bytes, bool read, bool write){};
    void (*clear_watchpoint)(unsigned slot){};
    void (*set_watch_handler)(watch_handler handler, void *opaque){};
    // The vCPUs that arm them (bit n: vCPU n; all at first), and the calling thread's vCPU.
    void (*set_watch_vcpus)(uint64_t mask){};
    unsigned (*current_vcpu)(){};
};
inline host_debug g_host_debug{};
