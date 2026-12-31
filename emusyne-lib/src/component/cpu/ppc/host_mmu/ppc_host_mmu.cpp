// The PowerPC binding of the host memory layer: the types, constants and policy hooks the layer's
// fragments need (STEP2-DESIGN.md, "The binding a guest supplies"), then the fragments, in this
// namespace. See ppc_host_mmu.h.
#include "helpers/ram_write_log.h"
#include "ppc_host_mmu.h"

#include <map>
#include "helpers/patient_lock.h"
#include <mutex>

#include "helpers/console_diagnostics.h"
#include "helpers/host_debug.h"
#include "helpers/host_memory/runs.h"
#include "helpers/host_memory/protection.h"
#if defined(_WIN32)
#include "helpers/host_memory/win32.h"
#else
#include <sys/mman.h>
#include <dlfcn.h>
#include <execinfo.h>
#include <sys/uio.h>
#include <pthread.h>
#include <signal.h>
#include <unistd.h>
#include <fcntl.h>
#endif
#include <algorithm>
#include <array>
#include <atomic>
#include <bitset>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <unordered_map>
#include <utility>
#include <vector>
#if defined(__APPLE__)
#include <sys/ucontext.h>
#elif defined(__linux__)
#include <ucontext.h>
#include <sys/syscall.h>
#endif

namespace PPC::host_mmu {
#if defined(_WIN32)
namespace win32 = host_memory::win32;
#endif

// The binding's types.
struct validation_chain {};
struct validation_state {
    validation_state *next{};
    validation_chain *chain{};
    void **slot{};
    void *entry{};
    void *context{};
    u32 linear{};
    u8 bank{};
    u8 primary_invalid{}, suffix_invalid{}, rearm{};
    void attach(validation_chain *owner) { chain = owner; }
};
struct dispatch_source_span {
    u32 physical_page{}, linear_page{}, begin{}, end{};
};
using checkpoint_handler = bool (*)(void *opaque, u64 address, u64 *gprs, u64 &pc);
using mapping_backend = host_memory::mapping_backend;

// The binding's constants: one read/write view; 32-bit linear addresses; a slot per word.
static constexpr u32 WINDOW_VIEWS = 2;
static constexpr u8 WRITE_VIEWS = 2;
static constexpr u8 ALL_VIEWS = (1u << WINDOW_VIEWS) - 1;
static constexpr u8 write_probe_alias = 0x20u;
static constexpr u32 LINEAR_BITS = 32;
static constexpr u32 LINEAR_PAGES = 1u << (LINEAR_BITS - 12);
static constexpr u32 KEY_BANK_SHIFT = LINEAR_BITS - 12;
static constexpr u32 SLOT_SHIFT = 1;
using publication_offset = u16;
static constexpr u32 HOST_DISPATCH_JIT_BANKS = 1;
static constexpr u8 HOST_DISPATCH_SLOW_BANK = SLOW_BANK;
static constexpr u8 CODE_WRITE_BEGIN = 1, CODE_WRITE_CANCEL = 2, CODE_WRITE_REARM = 3;
// Contexts share an address space only with their own key.
static constexpr u64 CONTEXT_SPACE_MASK = ~0ull;
static constexpr bool WINDOW_LEADING_GUARD = false;
static constexpr bool DISPATCH_PROOF_ENTRY = false;
// The thread inside the fault handler, to catch a fault there: each host thread's own, since the
// machine's threads may run on several (fault.inc reads it by this name).
static thread_local std::atomic<u64> fault_handler_thread{};
// At most this many contexts at once (each holds about 22 MB of per-page arrays).
static constexpr size_t MAX_CONTEXTS = 16;
// A vCPU record for each of the Xbox 360's six threads: in lockstep one host thread runs them all
// on record 0; in threaded mode each runs on a host thread of its own, bound to its own record
// (bind_thread). The seventh, the machine's device thread's (its command processor's RAM write log
// sessions); the eighth its clock's, where the command processor has a thread of its own.
static constexpr u32 VCPUS = 8;
struct policy_context {};
struct policy_context_set {};
struct policy_counters {};
struct policy_geometry {};

#include "helpers/host_memory/backing.h"
#include "helpers/host_memory/counters.h"
#include "helpers/host_memory/aperture.h"
#include "helpers/host_memory/window_set.h"

static_assert(HOST_DISPATCH_GUEST_PAGE_BYTES == 8192 && HOST_DISPATCH_SLOTS_PER_PAGE == 1024,
              "a 4 KB guest page's 1024 instructions have an 8-byte slot each");
static_assert(HOST_DISPATCH_SLOW_BANK == HOST_DISPATCH_JIT_BANKS, "the slow bank follows the hot banks");

// The policy: the client's callbacks; everything else as the layer does it by default.
static bool policy_allocate_arrays(policy_context &) { return true; }
static void policy_free_arrays(policy_context &) {}
static void policy_page_cleared(window_context *, u32) {}
static void policy_dispatch_page_dropped(window_context *, u32) {}
static void policy_dispatch_dropped(window_context *) {}
static void policy_mappings_dropped(window_context *) {}
static void policy_context_dropped(window_context *) {}
static void policy_page_mapped(u32) {}
static void policy_code_page_protecting(u32) {}
static void policy_context_published(u32 token, u64 key, u8 *dispatch, u8 *slow) {
    const client *c = g_backing.machine;
    if (c && c->context) c->context(c->opaque, token, key, dispatch, slow);
}
static void policy_windows_published() {
    const client *c = g_backing.machine;
    if (c && c->windows) c->windows(c->opaque, vcpu().read_window);
}
static void *policy_dispatch_fallback(u8 bank) {
    const client *c = g_backing.machine;
    return c && c->fallback ? c->fallback(c->opaque, bank) : nullptr;
}
static void policy_lfb_attached(u8 *) {}
static bool policy_fault(u32 linear, bool write, const u64 *gprs, u64 pc, const u64 *simd, u64 *resume_pc, bool outside,
                         const u64 *, const void *) {
    const client *c = g_backing.machine;
    return c && c->fault && c->fault(c->opaque, linear, write, outside, gprs, simd, pc, resume_pc);
}
static i32 policy_view_for(bool) { return -1; }
static u8 policy_view_alias(u32, bool) { return 0; }
static bool policy_map_views(u32, u32, u64, u32) { return true; }
static bool policy_revoke_views(u8 *, u64, size_t, u8) { return false; }
static i32 policy_classify_resident(u8 *, u32 &, bool &, u64, bool, u64, const u64 *) { return -1; }
// The window's upper half, where a 64-bit address lands, is never mapped.
static i32 policy_classify_view(u8 *address, u32 &linear, bool &write, u64 error) {
    const u8 *upper = vcpu().window_pool + g_geometry.window_bytes;
    if (address < upper || address >= upper + g_geometry.window_bytes) return -1;
    linear = UINT32_MAX;
    write = error != ~0ull && (error & 2) != 0;
    return 3;
}
static u64 policy_pool_bytes(u64) { return 2 * g_geometry.window_bytes; }
static u64 policy_first_view(u64) { return 0; }
static void policy_context_activated(window_context *) {}
static bool policy_setup_arrays(policy_context &) { return true; }
static void policy_setup_failed(policy_context &) {}
static void policy_setup_done(policy_context &) {}
static void contexts_gone();
static void policy_teardown_begin() { contexts_gone(); }
static void policy_teardown_end() {}
static bool policy_ram_write_fault(u32) { return false; }
static void policy_publication_noted(u32) {}
static bool policy_write_alias_requires_fault(u32) { return false; }

void *host_dispatch_publish(u8 bank, u32 linear, u32 physical, void *entry, void *fallback,
                            void *validation = nullptr, u32 byte_span = 0, u32 *owner_version = nullptr,
                            u8 *owner_rearm = nullptr, u32 second_physical_page = UINT32_MAX,
                            validation_chain *validations = nullptr);
void *host_dispatch_publish_sources(u8 bank, u32 linear, u32 physical, void *entry, void *fallback, void *validation,
                                   u32 byte_span, u32 *owner_version, u8 *owner_rearm,
                                   const dispatch_source_span *sources, u32 source_count,
                                   validation_chain *validations);

#include "helpers/host_memory/watch.inc"
#include "helpers/host_memory/backing.inc"
#include "helpers/host_memory/aperture.inc"
#include "helpers/host_memory/window_set.inc"
#include "helpers/host_memory/fault.inc"
#include "helpers/host_memory/lifecycle.inc"
#include "helpers/test_env.h"

bool setup(const client &machine, const u8 *old_ram, u32 ram_size, u8 **ram_out) {
    u8 *read{}, *write{};
    u32 *physical{};
    return setup(machine, old_ram, ram_size, ram_out, &read, &write, &physical);
}

bool active() { return g_backing.machine != nullptr; }

bool map_page_if(u32 linear, u32 physical, bool write, bool (*may)(void *opaque, u32 physical), void *opaque) {
    [[maybe_unused]] const layer_guard held_layer;
    return may(opaque, physical) && map_pages(linear & ~0xfffu, physical & ~0xfffu, 1, write);
}

// Contexts dropped for a new key (each then faults its pages in again), for the counters.
static std::atomic<u64> g_context_evictions{0};
// The keys a context was made or taken for, and how often (under the layer's lock).
static std::map<u64, u64> g_context_keys;

// Each host thread's contexts by the key's low five bits (its mode), found without the layer's lock: the kernel, the hypervisor
// and the title alternate thousands of times a second. Good while no context has changed its key since (contexts_moved,
// stepped before one is chosen for it): a thread makes the context its current one, which keeps it from being chosen, and
// then looks at the step again; the chooser steps first and then looks at who has it.
static std::atomic<u64> contexts_moved{1};
// (Four of each mode: a thread goes to and fro between a few address spaces, some thousand times a second, and each one not here
// takes the layer's lock and a search.)
struct own_contexts {
    static constexpr u32 WAYS = 4;
    u64 at{};
    std::array<std::array<u64, WAYS>, 32> key{};
    std::array<std::array<window_context *, WAYS>, 32> context{};
    std::array<u8, 32> next{};
    window_context *find(u32 mode, u64 k) const {
        for (u32 w = 0; w < WAYS; ++w)
            if (context[mode][w] && key[mode][w] == k) return context[mode][w];
        return nullptr;
    }
    void keep(u32 mode, u64 k, window_context *c) {
        const u32 w = next[mode]++ % WAYS;
        key[mode][w] = k, context[mode][w] = c;
    }
};
static thread_local own_contexts t_contexts;
static void contexts_gone() { contexts_moved.fetch_add(1, std::memory_order_seq_cst); }

// The backend told which host threads use a context's window (mapping_backend::used), each before it first does, under the layer's
// lock. A context is one guest thread's, and that thread's place changes: at first one host thread runs all six, later each its
// own, and the first is then no user of the others' any more. So one that takes up a context others have used leaves them out, but
// for any that has it current; and every context with several such users is gone through the same way. (contexts_moved stepped: one
// left out comes by here before it uses the context again.)
static void tell_users(window_context *context, u32 users, u32 me) {
    context->used_by = users;
    g_backing.backend.used(g_backing.backend.opaque, context->pool, static_cast<size_t>(g_geometry.window_pool_bytes), users, me);
}
static void note_window_used(window_context *context) {
    const u32 me = static_cast<u32>(&vcpu() - g_vcpus);
    if (!g_backing.backend.used || (context->used_by >> me & 1)) return;
    const auto having = [](const window_context *c) {
        u32 users = 0;
        for (u32 i = 0; i < VCPUS; ++i)
            if (std::atomic_ref<window_context *>(g_vcpus[i].current).load(std::memory_order_seq_cst) == c) users |= 1u << i;
        return users;
    };
    if (!context->used_by) return tell_users(context, 1u << me, me);
    contexts_gone();
    for (window_context *c : g_context_set.all)
        if (c != context && std::popcount(c->used_by) > 1) tell_users(c, having(c), me);
    tell_users(context, having(context) | 1u << me, me);
}

bool select_context(u64 key) {
    if (!g_backing.machine) return false;
    if (vcpu().current && vcpu().current->key == key) return true;
    own_contexts &own = t_contexts;
    const u32 mode = static_cast<u32>(key & 31);
    if (window_context *const context = own.at == contexts_moved.load(std::memory_order_acquire) ? own.find(mode, key) : nullptr) {
        window_context *const was = vcpu().current;
        std::atomic_ref<window_context *>(vcpu().current).store(context, std::memory_order_seq_cst);
        if (contexts_moved.load(std::memory_order_seq_cst) == own.at) {
            mirror_context(context);
            context->last_use = g_context_set.clock;
            return true;
        }
        vcpu().current = was;
    }
    if (const u64 moved = contexts_moved.load(std::memory_order_acquire); own.at != moved) own = {}, own.at = moved;
    [[maybe_unused]] const layer_guard held_layer;
    for (window_context *context : g_context_set.all)
        if (context->key == key) {
            note_window_used(context);
            activate_context(context);
            own.keep(mode, key, context);
            return true;
        }
    window_context *context = nullptr;
    // PPC_HOST_CONTEXTS=n: at most n (up to 64, the layer's own limit), for measuring.
    static const size_t most = [] {
        const char *n = test_env("PPC_HOST_CONTEXTS");
        return n ? std::min<size_t>(64, std::max<size_t>(1, std::strtoull(n, nullptr, 10))) : MAX_CONTEXTS;
    }();
    if (g_context_set.all.size() < most) {
        context = allocate_context(key);
        if (context) ++g_context_keys[key];
    }
    if (!context) {
        // Reuse the least recently used context that no vCPU has current.
        contexts_moved.fetch_add(1, std::memory_order_seq_cst);
        for (window_context *candidate : g_context_set.all)
            if (!context_in_use(candidate) && (!context || candidate->last_use < context->last_use))
                context = candidate;
        if (!context) return false;
        invalidate_context(context);
        if (context->used_by) tell_users(context, 0, static_cast<u32>(&vcpu() - g_vcpus));
        context->key = key;
        g_context_evictions.fetch_add(1, std::memory_order_relaxed);
        ++g_context_keys[key];
    }
    note_window_used(context);
    activate_context(context);
    return true;
}

bool current_context_facts(u64 key, context_facts &facts) {
    static_assert(offsetof(vcpu_state, current) == 0 && offsetof(vcpu_state, window_pool) == 8 &&
                  offsetof(vcpu_state, alias_listed) + sizeof(void *) == 8 + sizeof(facts.mirrors));
    facts.moved = contexts_moved.load(std::memory_order_seq_cst);
    window_context *const context = vcpu().current;
    if (!g_backing.machine || !context || context->key != key) return false;
    facts.context = context, facts.record = &vcpu(), facts.last_use = &context->last_use;
    std::memcpy(facts.mirrors, &vcpu().window_pool, sizeof facts.mirrors);
    return true;
}
const std::atomic<u64> &contexts_moved_step() { return contexts_moved; }
const u64 &context_use_clock() { return g_context_set.clock; }

u8 *window() { return vcpu().read_window; }
u8 *aperture() { return vcpu().current ? vcpu().current->dispatch : nullptr; }
u8 *slow_aperture() { return g_dispatch.slow_aperture; }

void revoke_physical(u32 physical_page) {
    const u32 begin = physical_page << 12;
    revoke_pending_ram(begin, begin + 4096, {}, nullptr);
}

void revoke_physical_range(u32 begin, u32 end) { revoke_pending_ram(begin & ~0xfffu, end, {}, nullptr); }

bool watch(u32 physical, u32 bytes, bool read, bool write) {
#if EMUSYNE_HW_WATCH
    if (!g_host_debug.set_watchpoint || !g_host_debug.watchpoints || !g_host_debug.watchpoints() || !g_backing.ram) return false;
    if (!bytes || (!read && !write) || (physical & 0xfffu) + bytes > 0x1000 || u64{physical} + bytes > g_backing.ram_bytes) return false;
    unwatch();
    {
        const std::lock_guard held(g_hw_watch_lock);
        g_hw_watch.physical = physical;
        g_hw_watch.bytes = bytes;
        g_hw_watch.read = read;
        g_hw_watch.write = write;
        g_hw_watch.unplaced = 0;
        g_hw_watch.slots.clear();
        hw_watch_arm(reinterpret_cast<u64>(g_backing.ram) + physical);
        if (g_hw_watch.slots.empty()) return false;
        g_hw_watch.on = true;
    }
    // The windows that show the page now: revoked, so each in use faults, is mapped again and armed.
    revoke_physical_range(physical & ~0xfffu, (physical & ~0xfffu) + 0x1000);
    return true;
#else
    (void)physical, (void)bytes, (void)read, (void)write;
    return false;
#endif
}

void unwatch() {
#if EMUSYNE_HW_WATCH
    const std::lock_guard held(g_hw_watch_lock);
    for (size_t slot = 0; slot < g_hw_watch.slots.size(); ++slot)
        if (g_hw_watch.slots[slot].live) g_host_debug.clear_watchpoint(static_cast<unsigned>(slot));
    g_hw_watch.slots.clear();
    g_hw_watch.on = false;
#endif
}

bool watched_physical(u64 address, u32 &physical, u64 &unplaced) {
#if EMUSYNE_HW_WATCH
    const std::lock_guard held(g_hw_watch_lock);
    unplaced = g_hw_watch.unplaced;
    for (const auto &v : g_hw_watch.slots)
        if (v.live && address >= v.address && address < v.address + g_hw_watch.bytes) {
            physical = g_hw_watch.physical + static_cast<u32>(address - v.address);
            return true;
        }
#else
    (void)address, (void)physical, (void)unplaced;
#endif
    return false;
}

void invalidate_all() {
    [[maybe_unused]] const layer_guard held_layer;
    for (window_context *context : g_context_set.all) {
        if (context == vcpu().current) sync_current_context();
        invalidate_context(context);
    }
    if (vcpu().current) mapped_linear_count() = 0;
}

void *publish(u8 bank, u32 linear, u32 physical, void *entry) {
    [[maybe_unused]] const layer_guard held_layer;
    return host_dispatch_publish(bank, linear, physical, entry, policy_dispatch_fallback(bank));
}

void *publish_if(u8 bank, u32 linear, u32 physical, void *entry, bool (*may)(void *opaque, u32 linear, u32 physical), void *opaque) {
    [[maybe_unused]] const layer_guard held_layer;
    return may(opaque, linear, physical) ? publish(bank, linear, physical, entry) : nullptr;
}

void invalidate_code(u32 physical_page) { host_dispatch_invalidate(physical_page); }
void invalidate_all_code() { host_dispatch_invalidate_all(); }

bool handle_resident_fault(u64 address, const u64 *gprs, u64 pc, u64 *resume_pc, u64 error, const u64 *simd) {
    return handle_resident_fault(address, gprs, pc, simd, resume_pc, nullptr, nullptr, error);
}

void print_counters() {
    std::fprintf(stderr,
                 "[ppc-hostmmu] faults=%llu read-maps=%llu write-maps=%llu invalidations=%llu revokes=%llu "
                 "contexts=%zu (evicted %llu) publishes=%llu slot-updates=%llu dispatch-faults=%llu code-invalidates=%llu\n",
                 static_cast<unsigned long long>(g_counters.faults),
                 static_cast<unsigned long long>(g_counters.read_maps),
                 static_cast<unsigned long long>(g_counters.write_maps),
                 static_cast<unsigned long long>(g_counters.invlpgs),
                 static_cast<unsigned long long>(g_counters.pending_revokes),
                 g_context_set.all.size(), static_cast<unsigned long long>(g_context_evictions.load()),
                 static_cast<unsigned long long>(g_counters.dispatch_publish_completions),
                 static_cast<unsigned long long>(g_counters.dispatch_slot_updates),
                 static_cast<unsigned long long>(g_counters.dispatch_fault_maps),
                 static_cast<unsigned long long>(g_counters.dispatch_invalidates));
    std::fprintf(stderr, "[ppc-hostmmu] RAM write log: %llu protections, %llu stores, %llu spurious faults retried\n",
                 static_cast<unsigned long long>(g_counters.write_log_protections),
                 static_cast<unsigned long long>(g_counters.write_log_stores),
                 static_cast<unsigned long long>(g_counters.spurious_ram_faults));
    std::fprintf(stderr, "[ppc-hostmmu] %zu context keys (key: times a context was made or taken for it):", g_context_keys.size());
    size_t shown = 0;
    for (const auto &[key, n] : g_context_keys)
        if (++shown <= 48) std::fprintf(stderr, " %llx:%llu", static_cast<unsigned long long>(key), static_cast<unsigned long long>(n));
    std::fprintf(stderr, "\n");
}

void describe_unowned(u64 address) {
    const auto range = [](const window_context *c, u64 &from, u64 &to) {
        from = c && c->dispatch ? reinterpret_cast<u64>(c->dispatch) : 0;
        to = from ? from + HOST_DISPATCH_TOTAL_BYTES : 0;
    };
    u64 from, to;
    const vcpu_state &mine = vcpu();
    range(mine.current, from, to);
    std::fprintf(stderr, "[ppc-hostmmu] unowned %llx: this thread's vCPU record %td, its context %p (key %llx) aperture %llx-%llx; "
                         "dispatch %s, machine %p\n",
                 static_cast<unsigned long long>(address), &mine - g_vcpus, static_cast<const void *>(mine.current),
                 static_cast<unsigned long long>(mine.current ? mine.current->key : ~0ull), static_cast<unsigned long long>(from),
                 static_cast<unsigned long long>(to), g_dispatch.enabled ? "on" : "off", static_cast<const void *>(g_backing.machine));
    for (u32 i = 0; i < VCPUS; ++i) {
        range(g_vcpus[i].current, from, to);
        std::fprintf(stderr, "[ppc-hostmmu]   record %u: context %p (key %llx) aperture %llx-%llx\n", i, static_cast<const void *>(g_vcpus[i].current),
                     static_cast<unsigned long long>(g_vcpus[i].current ? g_vcpus[i].current->key : ~0ull), static_cast<unsigned long long>(from),
                     static_cast<unsigned long long>(to));
    }
    size_t holders = 0;
    for (const window_context *c : g_context_set.all) {
        range(c, from, to);
        if (address >= from && address < to) {
            ++holders;
            std::fprintf(stderr, "[ppc-hostmmu]   the context holding it: %p (key %llx)\n", static_cast<const void *>(c),
                         static_cast<unsigned long long>(c->key));
        }
    }
    std::fprintf(stderr, "[ppc-hostmmu]   %zu contexts, %zu holding the address\n", g_context_set.all.size(), holders);
    // The dispatch fault's steps again (handle_host_dispatch_fault), to say which refused.
    range(mine.current, from, to);
    if (g_dispatch.enabled && address >= from && address < to) {
        const u8 bank = static_cast<u8>((address - from) / HOST_DISPATCH_APERTURE_BYTES);
        void *fallback = policy_dispatch_fallback(bank);
        const bool refreshed = refresh_dispatch_fallback(bank, fallback);
        errno = 0;
        void *mapped = refreshed ? map_memory(reinterpret_cast<void *>(address & ~u64{4095}), 4096, PROT_READ, MAP_FIXED | MAP_SHARED,
                                              g_backing.ram_fd, static_cast<u64>(g_dispatch.fallback_file_offset))
                                 : nullptr;
        std::fprintf(stderr, "[ppc-hostmmu]   bank %u: fallback %p, refreshed %d; mapped %p (errno %d); ram fd %d, fallback at file offset %llx\n",
                     bank, fallback, refreshed, mapped, errno, g_backing.ram_fd, static_cast<unsigned long long>(g_dispatch.fallback_file_offset));
    }
}

void bind_thread(unsigned index) {
    if (index < VCPUS) bind_vcpu(index);
}

void invalidate_matching(u32 linear, u32 pages, bool (*match)(u64 key, void *arg), void *arg) {
    [[maybe_unused]] const layer_guard held_layer;
    if (!g_backing.machine) return;
    const u32 first = linear >> 12;
    for (window_context *context : g_context_set.all) {
        if (!match(context->key, arg)) continue;
        for (u32 i = 0; i < pages && first + i < LINEAR_PAGES; ++i) revoke_linear_view(context, first + i);
    }
    g_counters.invlpgs += pages;
}

counter_values counters() {
    return {g_counters.faults, g_counters.read_maps, g_counters.write_maps, g_context_evictions.load(std::memory_order_relaxed),
            g_counters.dispatch_publish_completions, g_counters.dispatch_fault_maps, g_counters.dispatch_invalidates,
            g_counters.invlpgs, g_counters.write_log_protections, g_counters.write_log_stores};
}

} // namespace PPC::host_mmu

