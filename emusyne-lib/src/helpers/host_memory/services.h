#pragma once
// The services a host gives the guests' memory, declared once; each host implements them in its
// own directory under emusyne-host. Host runtimes include this, so it stands alone.
#include <cstddef>
#include <cstdint>
#include "fault_contexts.h"

struct MIR_code_alloc;

namespace host_memory {
enum class instruction_set : uint8_t { aarch64, x86_64 };
// A remap is an edit of the host's own page tables, or a call into the kernel.
enum class remap_cost : uint8_t { page_table_edit, system_call };
enum class memory_ordering : uint8_t { tso_inherent, tso_selectable, absent };

struct capabilities {
    // Guest code runs inside a VM the emulator owns (HVF, WHP, KVM), not as host process code.
    bool resident{};
    instruction_set isa{};
    remap_cost remap{};
    memory_ordering ordering{};
    uint32_t host_page_bytes{};
    uint32_t granule_bytes{};
    // Zero when the host does not say.
    uint8_t address_bits{};
    uint8_t vcpus{};
    // The in-process mapping backend is built for this operating system.
    bool process_mapping{};
    bool in_place_service{};
    bool wake{};
    bool dirty_log{};
    bool exception_reflection{};
    // A fault's access kind reaches the handler (fault_access::read or write, never unknown).
    bool fault_direction{};
};

// mmap-shaped: a backing is a file (fd, offset) whose pages a window maps.
struct mapping_backend {
    void *opaque{};
    bool (*backing)(void *, int32_t fd, uint64_t offset, void *address, size_t bytes){};
    bool (*window)(void *, void *address, size_t bytes){};
    void *(*map)(void *, void *address, size_t bytes, int32_t protection, int32_t flags,
                 int32_t fd, uint64_t offset){};
    int32_t (*protect)(void *, void *address, size_t bytes, int32_t protection){};
    int32_t (*unmap)(void *, void *address, size_t bytes){};
    int32_t (*commit)(void *, void *address, size_t bytes){};
    // Optional: every edit made so far from outside the guest (unmap, protect) in effect before it returns, where
    // the guest's CPUs take such edits lazily (HVF's vCPUs invalidate their TLBs when they next enter). The RAM
    // write log arms pages with it: a store through a translation the guest still caches would escape the log.
    void (*settle)(void *){};
    // Optional: edits made between hold(true) and hold(false) reach the guest's other CPUs together, before hold(false)
    // returns, where each would else ask every one of them and wait (KVM's several VPs). Held briefly: another CPU's
    // edits wait for it.
    void (*hold)(void *, bool){};
    // Optional: the guest's CPUs that use this window of guest memory from now on, a bit each by the guest's own numbers; `me` the
    // calling one's, called before it first uses the window, or after it left some CPU out that no longer does. An edit of a
    // window's pages need reach only the CPUs that use it.
    void (*used)(void *, void *address, size_t bytes, uint32_t users, uint32_t me){};
};

// A fault in memory a guest owns, as every host hands it over: the host address that faulted, which
// way the access went (unknown where the host cannot tell), and the registers at the fault, which
// the handler may change. The handler answers not_ours (the host passes the fault on: the handler
// before it, or a report), retry (it mapped or opened the page: the instruction runs again) or
// resume (it changed the context: run from it). It may instead leave by a non-local jump where the
// host's entry allows one (a signal handler, a VM's continuation in C, a vectored handler).
enum class fault_access : uint8_t { read, write, unknown };
enum class fault_result : uint8_t { not_ours, retry, resume };
#if defined(__x86_64__) || defined(_M_X64) || defined(__aarch64__) || defined(_M_ARM64)
using fault_handler = fault_result (*)(void *opaque, uint64_t address, fault_access access,
                                       host_fault_context &context);
#endif

// The host as a guest's runtime sees it, one table per host (HVF, WHP, KVM: el1::host_table(); the process:
// process_host()), so a binary may hold two. A null entry is one the host does not offer.
struct host {
    const char *name{};
    const capabilities &(*capabilities)(){};
    // What the host needs ready before anything below (a resident host: before its VM exists).
    bool (*prepare)(){};
    // fn(arg) where guest code runs: in the VM on a resident host, in place on the process host. -1
    // when the run stopped where the host cannot follow it; abandoned_reason then says why.
    int (*run)(int (*fn)(void *), void *arg){};
    const char *(*abandoned_reason)(){};
    // Address space for a guest's windows, PROT_NONE; a resident host's VM knows it.
    void *(*reserve)(size_t bytes){};
    // A resident host's mapping backend, installed over the backings and windows (mapping.h). Null
    // on the process host, where the operating system's own calls map.
    mapping_backend (*mapping)(){};
    // Faults in [address, address + bytes) go to handler; one not_ours is the host's to report (a
    // resident host ends the run and names it; the process host passes it on to the process's
    // handler before). A resident host takes these, its backings and services, before its first run.
    bool (*set_fault_handler)(void *address, size_t bytes, fault_handler handler, void *opaque){};
    // The checkpoint: a page whose store, once armed, traps to handler at the store (keep it short;
    // it may disarm). The running thread arms and disarms it.
    bool (*set_checkpoint)(void *page, fault_handler handler, void *opaque){};
    bool (*arm_checkpoint)(){};
    void (*disarm_checkpoint)(){};
    // The timer: handler on the running thread once the guest counter reaches the compare; it
    // returns the next compare, or 0.
    bool (*set_timer)(uint64_t (*handler)(void *opaque, uint64_t counter), void *opaque){};
    void (*schedule_timer)(uint64_t compare){};
    uint64_t (*counter)(){};
    uint64_t (*counter_frequency)(){};
    // A host service, called where guest code runs and answered on the host's side.
    bool (*set_service)(unsigned id, size_t request_bytes, int (*handler)(void *opaque, void *request),
                        void *opaque){};
    int (*call_service)(unsigned id, void *request){};
    // Code memory: a MIR allocator (map, protect, write) whose code runs where guest code runs.
    MIR_code_alloc *(*code_memory)(){};
};

// Host memory mapped writable into a reserved window by address.
struct window_backend {
    bool (*resident)(){};
    void *(*reserve)(size_t bytes, void *at){};
    bool (*map)(uint64_t va, const void *backing, size_t bytes){};
    bool (*unmap)(uint64_t va, size_t bytes){};
};
} // namespace host_memory
