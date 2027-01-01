#pragma once
// The PowerPC binding of the host memory layer (helpers/host_memory), 2026-12-01: its windows (a
// guest effective address's data, at window + EA) and its dispatch aperture (a slot per 4-byte
// instruction, SLOT_SHIFT 1), for the Xbox 360's cached interpreter (X360_PPC_CI_DESIGN.md).
//
// Linear addresses are 32-bit effective addresses. A 64-bit effective address above 4 GB is never
// mapped: the window's reservation is 8 GB, and its upper half faults to the guest's slow path.
// Contexts are keyed by the guest's translation regime (the caller's key).
#include <atomic>
#include <cstddef>
#include "helpers/int.h"
#include "helpers/host_memory/services.h"

namespace PPC::host_mmu {

// Aperture banks: bank 0 the blocks built for the running state; the slow bank (1) those whose
// entry guard failed there.
static constexpr u8 HOT_BANK = 0, SLOW_BANK = 1;

struct client {
    u32 lfb_base{}, lfb_bytes{};
    bool host_dispatch{};
    void *opaque{};
    // A context became current: its token, key and aperture (the slow aperture is shared).
    void (*context)(void *opaque, u32 token, u64 key, u8 *dispatch, u8 *slow){};
    // The current context's window moved.
    void (*windows)(void *opaque, u8 *window){};
    // What an empty slot of `bank` holds (the miss entry, a P).
    void *(*fallback)(void *opaque, u8 bank){};
    // A fault in a window: the 32-bit linear address (UINT32_MAX in the never-mapped half, with
    // outside set), the direction and the host state: its GPRs, and its SIMD registers (the AArch64
    // fault context's 32 low halves, then its 32 high halves; null where none was saved). True when
    // handled; resume_pc may move.
    bool (*fault)(void *opaque, u32 linear, bool write, bool outside, const u64 *gprs, const u64 *simd, u64 pc,
                  u64 *resume_pc){};
};

bool prepare_resident_layout(void *(*reserve)(size_t));
// The layer takes the guest's RAM: old_ram is copied into its backing, which *ram_out points to.
bool setup(const client &machine, const u8 *old_ram, u32 ram_size, u8 **ram_out);
bool install_mapping_backend(const host_memory::mapping_backend &backend);
void remove_mapping_backend();
void teardown();
bool active();

// Make the context with `key` current, reusing it if it exists, else a new one (the least
// recently used one is dropped when there are too many).
bool select_context(u64 key);
// What makes this thread's current context its current one again without a call, where it is `key`'s: `moved` (the step
// contexts_moved() reads now: while it does, no context has another's key), the context, this thread's record (its first word
// the current context, `mirrors` after it), and where the context notes its last use. After writing the record's first word
// (a full barrier) the step is to be read again, and the old context put back where it changed (select_context).
struct context_facts {
    u64 moved{};
    void *context{}, *record{};
    u64 *last_use{};
    u8 mirrors[96]{};
};
bool current_context_facts(u64 key, context_facts &facts);
const std::atomic<u64> &contexts_moved_step();
const u64 &context_use_clock();
// The calling host thread runs on vCPU record `index` (0-5) from now on: its own current context.
void bind_thread(unsigned index);
// The layer's counters now (for a profiler's deltas): faults, read and write maps, contexts evicted,
// dispatch publishes, dispatch fault maps, code invalidations; pages revoked from contexts
// (invalidate_matching), the RAM write log's protections and the stores it caught.
struct counter_values {
    u64 faults, read_maps, write_maps, evictions, publishes, dispatch_faults, code_invalidates;
    u64 revoked_pages{}, log_protections{}, log_stores{};
};
counter_values counters();
u8 *window();
u8 *aperture();
u8 *slow_aperture();

bool map_page(u32 linear, u32 physical, bool write);
// The same where `may` still lets the page be mapped, asked under the layer's lock: a page whose mappings another
// thread revokes after changing what `may` reads (marked, then revoked) is either refused here or mapped before that
// revoke, which then takes the mapping away. Asked before map_page, it could be marked and revoked in between and
// mapped after.
bool map_page_if(u32 linear, u32 physical, bool write, bool (*may)(void *opaque, u32 physical), void *opaque);
// One linear page, in every context of the current address space.
void invalidate(u32 linear);
// Every mapping of a physical page, in every context: its windows and its aperture pages.
void revoke_physical(u32 physical_page);
// Every mapping of the physical pages from `begin` to `end` (bytes), in every context.
void revoke_physical_range(u32 begin, u32 end);
// EMUSYNE_HW_WATCH builds (helpers/host_debug.h): the host CPU's watchpoints on `bytes` of RAM at
// `physical` (one 4 KB page at most), through every view the layer has of them: RAM's own at once,
// and each window page as it is mapped onto them, its watchpoint freed as it is revoked
// (helpers/host_memory/watch.inc); the page is revoked from every window first, so each view in use
// is mapped and armed again. False where not built in, the host gives none, or not one page's.
bool watch(u32 physical, u32 bytes, bool read, bool write);
void unwatch();
// A watched view's address: the physical address it shows; and how many views found no watchpoint.
bool watched_physical(u64 address, u32 &physical, u64 &unplaced);
// Every context's mappings.
void invalidate_all();
// `pages` linear pages from `linear` in every context whose key `match` accepts (other vCPUs'
// current ones too): their window views and dispatch slots, as a translation they used changed.
void invalidate_matching(u32 linear, u32 pages, bool (*match)(u64 key, void *arg), void *arg);

// The aperture: the slot for `linear` (whose page is `physical`'s) holds `entry` in `bank`.
// Returns the current aperture, or nullptr where the layer refuses.
void *publish(u8 bank, u32 linear, u32 physical, void *entry);
// The same where `may` still lets it, asked under the layer's lock (as map_page_if).
void *publish_if(u8 bank, u32 linear, u32 physical, void *entry, bool (*may)(void *opaque, u32 linear, u32 physical), void *opaque);
// Every slot of the blocks built from a physical page goes back to the fallback.
void invalidate_code(u32 physical_page);
void invalidate_all_code();

// `simd`: the fault context's SIMD registers (32 low halves, then 32 high halves), or null.
bool handle_resident_fault(u64 address, const u64 *gprs, u64 pc, u64 *resume_pc, u64 error, const u64 *simd = nullptr);

// The RAM write log's host side (helpers/host_memory/backing.inc, for helpers/ram_write_log.h):
// the pages written since they were armed, arming pages again (read-only in every view the guest
// writes through, so its next store there is caught), the pages other threads' stores reached, and
// the layer's unprotected view of RAM.
bool write_log_fetch(u64 *bits, size_t pages);
bool write_log_reprotect(const u64 *bits, size_t pages);
bool write_log_rearm_later(const u64 *bits, size_t pages);
bool write_log_armed_since(u64 *bits, size_t pages);
bool write_log_take_foreign();
// A debugging aid: the page's write-log state and its mappings in every context, as text.
void write_log_audit(u32 physical, char *out, size_t size);
u8 *host_view();
void print_counters();
// An unowned fault's diagnosis (a fault the layer did not claim): the faulting thread's vCPU record,
// its current context and aperture, every record's, and the context whose aperture holds `address`.
void describe_unowned(u64 address);

} // namespace PPC::host_mmu
