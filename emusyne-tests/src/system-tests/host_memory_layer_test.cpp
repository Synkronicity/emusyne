#include "helpers/int.h"
#include "helpers/console_diagnostics.h"
#include "helpers/host_memory/runs.h"
#include "helpers/host_memory/protection.h"
#include "helpers/patient_lock.h"
#include <cstdio>

#if (defined(__aarch64__) && (defined(__APPLE__) || defined(__linux__))) || (defined(__x86_64__) && defined(__linux__))

#include <sys/mman.h>
#if defined(__APPLE__)
#include <mach/mach.h>
#endif
#if defined(__x86_64__) && defined(__linux__)
#include <dlfcn.h>
#include <execinfo.h>
#include <sys/uio.h>
#endif
#include <pthread.h>
#include <signal.h>
#include <unistd.h>
#include <fcntl.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <bitset>
#include <cassert>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>
#if defined(__APPLE__)
#include <sys/ucontext.h>
#elif defined(__linux__)
#include <ucontext.h>
#include <sys/syscall.h>
#endif
#ifndef MAP_ANONYMOUS
#define MAP_ANONYMOUS MAP_ANON
#endif

// The RAM write log's part the layer calls (helpers/ram_write_log.h): the pages a caught store was told of.
namespace jsm {
static struct {
    std::vector<size_t> pages;
    void stored(size_t page) { pages.push_back(page); }
} g_ram_write_log;
}

namespace layer_test {

// A guest that is not x86: the binding the layer needs, and a policy that records what it is told.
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
struct client {
    u32 lfb_base{}, lfb_bytes{};
    bool host_dispatch{};
};
struct dispatch_source_span {
    u32 physical_page{}, linear_page{}, begin{}, end{};
};
using checkpoint_handler = bool (*)(void *opaque, u64 address, u64 *gprs, u64 &pc);
struct mapping_backend {
    void *opaque{};
    bool (*backing)(void *, i32 fd, u64 offset, void *address, size_t bytes){};
    bool (*window)(void *, void *address, size_t bytes){};
    void *(*map)(void *, void *address, size_t bytes, i32 protection, i32 flags, i32 fd, u64 offset){};
    i32 (*protect)(void *, void *address, size_t bytes, i32 protection){};
    i32 (*unmap)(void *, void *address, size_t bytes){};
    i32 (*commit)(void *, void *address, size_t bytes){};
    void (*settle)(void *){};
    void (*hold)(void *, bool){};
};

static constexpr u32 WINDOW_VIEWS = 2;
static constexpr u8 WRITE_VIEWS = 2;
static constexpr u8 ALL_VIEWS = (1u << WINDOW_VIEWS) - 1;
static constexpr u8 write_probe_alias = 0x20u;
static constexpr u32 LINEAR_BITS = 32;
static constexpr u32 LINEAR_PAGES = 1u << (LINEAR_BITS - 12);
static constexpr u32 KEY_BANK_SHIFT = LINEAR_BITS - 12;
// x86's slot per byte by default; built again with a slot per 4-byte word (SLOT_SHIFT 1), the
// PowerPC binding's.
#ifndef LAYER_TEST_SLOT_SHIFT
#define LAYER_TEST_SLOT_SHIFT 3
#endif
static constexpr u32 SLOT_SHIFT = LAYER_TEST_SLOT_SHIFT;
// One vCPU by default; built again with four, as a guest with several hardware threads binds it.
#ifndef LAYER_TEST_VCPUS
#define LAYER_TEST_VCPUS 1
#endif
static constexpr u32 VCPUS = LAYER_TEST_VCPUS;
using publication_offset = u16;
static constexpr u32 HOST_DISPATCH_JIT_BANKS = 4;
static constexpr u8 HOST_DISPATCH_SLOW_BANK = 4;
static constexpr u8 CODE_WRITE_BEGIN = 1, CODE_WRITE_CANCEL = 2, CODE_WRITE_REARM = 3;
static constexpr u64 CONTEXT_SPACE_MASK = ~(3ull << 48);
static constexpr bool WINDOW_LEADING_GUARD = false;
static constexpr bool DISPATCH_PROOF_ENTRY = false;
static std::atomic<u64> handler_thread{};
static constexpr std::atomic<u64> &fault_handler_thread = handler_thread;
struct policy_context {};
struct policy_context_set {};
struct policy_counters {};
struct policy_geometry {};

#include "helpers/host_memory/backing.h"
#include "helpers/host_memory/counters.h"
#include "helpers/host_memory/aperture.h"
#include "helpers/host_memory/window_set.h"

struct policy_record {
    u32 token{};
    u64 key{};
    u8 *dispatch{}, *slow{};
    u32 tokens_published{}, windows_published{}, activations{}, contexts_dropped{}, pages_mapped{};
    u32 publications_noted{}, setups{}, teardowns{};
    std::vector<u32> protected_code_pages;
    std::vector<u32> write_fault_pages;
};
static policy_record g_policy;
static void *const fake_fallback[HOST_DISPATCH_JIT_BANKS + 1]{
    reinterpret_cast<void *>(0xFA110), reinterpret_cast<void *>(0xFA111), reinterpret_cast<void *>(0xFA112),
    reinterpret_cast<void *>(0xFA113), reinterpret_cast<void *>(0xFA114)};

static bool policy_allocate_arrays(policy_context &) { return true; }
static void policy_free_arrays(policy_context &) {}
static void policy_page_cleared(window_context *, u32) {}
static void policy_dispatch_page_dropped(window_context *, u32) {}
static void policy_dispatch_dropped(window_context *) {}
static void policy_mappings_dropped(window_context *) {}
static void policy_context_dropped(window_context *) { g_policy.contexts_dropped++; }
static void policy_page_mapped(u32) { g_policy.pages_mapped++; }
static void policy_code_page_protecting(u32 physical_page) { g_policy.protected_code_pages.push_back(physical_page); }
static void policy_context_published(u32 token, u64 key, u8 *dispatch, u8 *slow) {
    g_policy.token = token;
    g_policy.key = key;
    g_policy.dispatch = dispatch;
    g_policy.slow = slow;
    g_policy.tokens_published++;
}
static void policy_windows_published() { g_policy.windows_published++; }
static void *policy_dispatch_fallback(u8 bank) { return fake_fallback[bank]; }
static void policy_lfb_attached(u8 *) {}
static bool policy_fault(u32, bool, const u64 *, u64, const u64 *, u64 *, bool, const u64 *, const void *) { return false; }
static i32 policy_view_for(bool) { return -1; }
static u8 policy_view_alias(u32, bool) { return 0; }
static bool policy_map_views(u32, u32, u64, u32) { return true; }
static bool policy_revoke_views(u8 *, u64, size_t, u8) { return false; }
static i32 policy_classify_resident(u8 *, u32 &, bool &, u64, bool, u64, const u64 *) { return -1; }
static i32 policy_classify_view(u8 *, u32 &, bool &, u64) { return -1; }
static u64 policy_pool_bytes(u64 window_span) { return window_span; }
static u64 policy_first_view(u64) { return 0; }
static void policy_context_activated(window_context *) { g_policy.activations++; }
static bool policy_setup_arrays(policy_context &) { return true; }
static void policy_setup_failed(policy_context &) {}
static void policy_setup_done(policy_context &) { g_policy.setups++; }
static void policy_teardown_begin() { g_policy.teardowns++; }
static void policy_teardown_end() {}
static bool policy_ram_write_fault(u32 page) {
    g_policy.write_fault_pages.push_back(page);
    return false;
}
static void policy_publication_noted(u32) { g_policy.publications_noted++; }
static bool policy_write_alias_requires_fault(u32) { return false; }
void *host_dispatch_publish(u8 bank, u32 linear, u32 physical, void *entry, void *fallback,
                            void *validation = nullptr, u32 byte_span = 0, u32 *owner_version = nullptr,
                            u8 *owner_rearm = nullptr, u32 second_physical_page = UINT32_MAX,
                            validation_chain *validations = nullptr);
void *host_dispatch_publish_sources(u8 bank, u32 linear, u32 physical, void *entry, void *fallback, void *validation,
                                   u32 byte_span, u32 *owner_version, u8 *owner_rearm,
                                   const dispatch_source_span *sources, u32 source_count,
                                   validation_chain *validations);

#include "helpers/host_memory/backing.inc"
#include "helpers/host_memory/aperture.inc"
#include "helpers/host_memory/watch.inc"
#include "helpers/host_memory/window_set.inc"
#include "helpers/host_memory/fault.inc"
#include "helpers/host_memory/lifecycle.inc"

// The backend: every call recorded. A call on whole host pages is also made on the process, so
// that the layer can write the slot pages it maps; a 4 KiB call on a larger-paged host is only
// recorded, like a stage-2 mapping under EL1.
struct backend_call {
    char op;
    u8 *address;
    size_t bytes;
    i32 protection, flags, fd;
    u64 offset;
};
static std::vector<backend_call> g_calls;
static size_t g_host_page;

// The backend's hold: how deep now, how often taken, the edits (protect, unmap) of the hold in progress, the most in one, and
// those made outside any.
static struct { int depth{}, taken{}, edits{}, most{}, outside{}; } g_held;
static void count_edit() {
    if (!g_held.depth) ++g_held.outside;
    else g_held.most = std::max(g_held.most, ++g_held.edits);
}

static bool whole_pages(const void *address, size_t bytes, u64 offset = 0) {
    return !(reinterpret_cast<uintptr_t>(address) % g_host_page) && !(bytes % g_host_page) && !(offset % g_host_page);
}

static mapping_backend fake_backend() {
    mapping_backend backend{};
    backend.backing = [](void *, i32, u64, void *, size_t) { return true; };
    backend.window = [](void *, void *, size_t) { return true; };
    backend.map = [](void *, void *address, size_t bytes, i32 protection, i32 flags, i32 fd, u64 offset) -> void * {
        g_calls.push_back({'m', static_cast<u8 *>(address), bytes, protection, flags, fd, offset});
        if (whole_pages(address, bytes, offset))
            return ::mmap(address, bytes, protection, flags, fd, static_cast<off_t>(offset));
        // A private slot page smaller than the host's page (8 KiB at a slot per word, on a 16 KiB
        // host): the layer writes its slots at once, so back it with the host pages round it.
        if (flags & MAP_ANONYMOUS) {
            const uintptr_t begin = reinterpret_cast<uintptr_t>(address) & ~(uintptr_t{g_host_page} - 1);
            const uintptr_t end = (reinterpret_cast<uintptr_t>(address) + bytes + g_host_page - 1) & ~(uintptr_t{g_host_page} - 1);
            if (::mmap(reinterpret_cast<void *>(begin), end - begin, protection, flags, -1, 0) == MAP_FAILED)
                return MAP_FAILED;
        }
        return address;
    };
    backend.protect = [](void *, void *address, size_t bytes, i32 protection) -> i32 {
        g_calls.push_back({'p', static_cast<u8 *>(address), bytes, protection, 0, -1, 0});
        count_edit();
        return whole_pages(address, bytes) ? ::mprotect(address, bytes, protection) : 0;
    };
    backend.unmap = [](void *, void *address, size_t bytes) -> i32 {
        g_calls.push_back({'u', static_cast<u8 *>(address), bytes, 0, 0, -1, 0});
        count_edit();
        if (whole_pages(address, bytes) &&
            ::mmap(address, bytes, PROT_NONE, MAP_FIXED | MAP_PRIVATE | MAP_ANONYMOUS, -1, 0) == MAP_FAILED)
            return -1;
        return 0;
    };
    backend.hold = [](void *, bool on) {
        g_held.depth += on ? 1 : -1;
        if (on) ++g_held.taken, g_held.edits = 0;
    };
    return backend;
}

// The process's address space in use, reserved ranges included.
static u64 virtual_bytes() {
#if defined(__APPLE__)
    task_vm_info_data_t info{};
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
    return task_info(mach_task_self(), TASK_VM_INFO, reinterpret_cast<task_info_t>(&info), &count) == KERN_SUCCESS
        ? info.virtual_size : 0;
#else
    unsigned long long pages = 0;
    if (FILE *f = std::fopen("/proc/self/statm", "r")) {
        if (std::fscanf(f, "%llu", &pages) != 1) pages = 0;
        std::fclose(f);
    }
    return pages * static_cast<u64>(sysconf(_SC_PAGESIZE));
#endif
}

static bool called(char op, const void *address, size_t bytes, i32 protection = -1) {
    for (const backend_call &c : g_calls)
        if (c.op == op && c.address == address && c.bytes == bytes && (protection < 0 || c.protection == protection))
            return true;
    return false;
}

static int g_failures;
#define CHECK(condition)                                                                   \
    do {                                                                                   \
        if (!(condition)) {                                                                \
            std::fprintf(stderr, "host-memory layer: line %d: %s\n", __LINE__, #condition); \
            ++g_failures;                                                                  \
        }                                                                                  \
    } while (0)

static void **slot_page(u8 *base, u8 bank, u32 page) {
    return reinterpret_cast<void **>(base + static_cast<u64>(bank) * HOST_DISPATCH_APERTURE_BYTES +
                                     static_cast<u64>(page) * HOST_DISPATCH_GUEST_PAGE_BYTES);
}

// Several vCPUs at once: each thread binds its own vCPU, takes a context (two threads to each), and
// maps, revokes and protects pages that the others map too. In turns by a seeded schedule, so a
// failure replays; or freely, for the thread sanitizer. Returns a digest of the windows.
static u64 xorshift(u64 &x) {
    x ^= x << 13; x ^= x >> 7; x ^= x << 17;
    return x;
}

static bool windows_agree(window_context *context, u32 regions) {
    bool ok = true;
    for (u32 t = 0; t < regions; t++)
        for (u32 n = 0; n < 16; n++) {
            const u32 page = (0x80'0000 + t * 0x10'0000) / 4096 + n;
            const u8 flags = context->mapping_flags[page];
            if ((flags & ALL_VIEWS) && !context->physical_page[page]) ok = false;
            if (!context->physical_page[page] && (flags & ALL_VIEWS)) ok = false;
        }
    // The mapped-page list: distinct, listed, and every listed page in it.
    std::vector<u8> seen(LINEAR_PAGES / 8 + 1, 0);
    for (u32 n = 0; n < context->mapped_linear_pages; n++) {
        const u32 page = context->mapped_linear_page[n];
        if ((seen[page / 8] >> (page % 8)) & 1 || !context->listed_page[page]) ok = false;
        seen[page / 8] |= static_cast<u8>(1u << (page % 8));
    }
    // Each alias list: linked both ways, each member listed under that physical page, no cycle.
    for (u32 physical = 0x30; physical < 0x40; physical++) {
        u32 at = context->alias_head[physical], prev = 0, steps = 0;
        while (at && steps++ < 4096) {
            if (context->alias_listed[at - 1] != physical + 1 || context->alias_prev[at - 1] != prev) ok = false;
            prev = at;
            at = context->alias_next[at - 1];
        }
        if (at) ok = false;
    }
    return ok;
}

static u64 storm(window_context *const *contexts, u64 seed, bool turns) {
    constexpr u32 threads = VCPUS, ops = 400;
    std::vector<u32> schedule(threads * ops);
    {
        u64 x = seed | 1;
        std::vector<u32> left(threads, ops);
        for (u32 &who : schedule) {
            u32 pick;
            do pick = static_cast<u32>(xorshift(x) % threads); while (!left[pick]);
            left[pick]--;
            who = pick;
        }
    }
    {
        const layer_guard held;
        invalidate_context(contexts[0]);
        invalidate_context(contexts[1]);
    }
    std::atomic<u32> step{0};
    std::vector<std::thread> pool;
    for (u32 t = 0; t < threads; t++)
        pool.emplace_back([&, t] {
            bind_vcpu(t);
            {
                const layer_guard held;
                activate_context(contexts[t % 2]);
            }
            u64 x = ((seed + t) * 0x9E37'79B9'7F4A'7C15ull) | 1;
            for (u32 n = 0; n < ops; n++) {
                if (turns)
                    while (schedule[step.load(std::memory_order_acquire)] != t) std::this_thread::yield();
                const u64 r = xorshift(x);
                const u32 linear = 0x80'0000 + t * 0x10'0000 + static_cast<u32>(r % 16) * 0x1000;
                const u32 physical = 0x3'0000 + static_cast<u32>((r >> 8) % 16) * 0x1000;
                switch ((r >> 16) % 4) {
                case 0:
                case 1: (void)map_page(linear, physical, (r >> 20) & 1); break;
                case 2: invalidate(linear); break;
                default: protect_code_page(physical >> 12); break;
                }
                if (turns) step.fetch_add(1, std::memory_order_release);
            }
        });
    for (std::thread &each : pool) each.join();
    bind_vcpu(0);
    u64 digest = 0xCBF2'9CE4'8422'2325ull;
    for (u32 c = 0; c < 2; c++) {
        CHECK(windows_agree(contexts[c], threads));
        for (u32 t = 0; t < threads; t++)
            for (u32 n = 0; n < 16; n++) {
                const u32 page = (0x80'0000 + t * 0x10'0000) / 4096 + n;
                digest = (digest ^ contexts[c]->mapping_flags[page]) * 0x100'0000'01B3ull;
                digest = (digest ^ contexts[c]->physical_page[page]) * 0x100'0000'01B3ull;
                digest = (digest ^ contexts[c]->alias_listed[page]) * 0x100'0000'01B3ull;
            }
        digest = (digest ^ contexts[c]->mapped_linear_pages) * 0x100'0000'01B3ull;
    }
    return digest;
}

static int run() {
    g_host_page = static_cast<size_t>(sysconf(_SC_PAGESIZE));
    console_diagnostics = false;
    static std::vector<u8> old_ram(1u << 20, 0x5a);
    CHECK(prepare_resident_layout([](size_t bytes) -> void * {
        return ::mmap(nullptr, bytes, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    }));
    u8 *ram{}, *read{}, *write{};
    u32 *physical{};
    client machine{};
    machine.lfb_base = 0xE000'0000u;
    machine.host_dispatch = true;
    const u64 reserved_before = virtual_bytes();
    if (!setup(machine, old_ram.data(), static_cast<u32>(old_ram.size()), &ram, &read, &write, &physical)) {
        std::fprintf(stderr, "host-memory layer: setup failed\n");
        return 1;
    }
    CHECK(ram && ram[0] == 0x5a && read == vcpu().window_pool && write == read);
    CHECK(physical == vcpu().physical_page && g_policy.setups == 1);
    CHECK(g_policy.tokens_published == 1 && g_policy.token == 1 && g_policy.slow == g_dispatch.slow_aperture);
    CHECK(install_mapping_backend(fake_backend()));

    // Contexts by key: each its own pool, arrays, aperture and token; activation publishes them.
    window_context *const initial = vcpu().current;
    window_context *const a = allocate_context(0x1000);
    window_context *const b = allocate_context(0x1000 | (1ull << 48));
    CHECK(a && b && a != b && a->pool != b->pool && a->dispatch && a->dispatch != b->dispatch);
    CHECK(a->key == 0x1000 && a->token != b->token && g_context_set.all.size() == 3);
    activate_context(a);
    CHECK(vcpu().current == a && vcpu().window_pool == a->pool &&
          vcpu().physical_page == a->physical_page && g_policy.activations == 1);
    CHECK(g_policy.key == 0x1000 && g_policy.token == a->token && g_policy.dispatch == a->dispatch);

    // Map and revoke: a read view, then a write view, then INVLPG.
    g_calls.clear();
    CHECK(map_pages(0x40'0000, 0x1'0000, 2, false));
    CHECK(called('m', a->pool + 0x40'0000, 0x2000, PROT_READ));
    CHECK(a->mapping_flags[0x400] == 1 && a->physical_page[0x400] == 0x10 + 1 && a->physical_page[0x401] == 0x11 + 1);
    CHECK(map_page(0x40'0000, 0x1'0000, true));
    CHECK(called('m', a->pool + 0x40'0000, 0x1000, PROT_READ | PROT_WRITE) && a->mapping_flags[0x400] == ALL_VIEWS);
    CHECK(g_counters.read_maps == 2 && g_counters.write_maps == 1);
    invalidate(0x40'0000);
    CHECK(called('u', a->pool + 0x40'0000, 0x1000) && !a->mapping_flags[0x400] && !a->physical_page[0x400]);
    CHECK(a->mapping_flags[0x401] == 1 && g_counters.invlpgs == 1);

    // Alias lists: one physical page written through two linear pages here and one in b; protecting
    // it as code takes every write view away.
    CHECK(map_page(0x50'0000, 0x2'0000, true) && map_page(0x60'0000, 0x2'0000, true));
    CHECK(a->alias_head[0x20] == 0x600 + 1 && a->alias_next[0x600] == 0x500 + 1);
    activate_context(b);
    CHECK(map_page(0x70'0000, 0x2'0000, true));
    activate_context(a);
    g_calls.clear();
    protect_code_page(0x20);
    CHECK(called('p', a->pool + 0x50'0000, 0x1000, PROT_READ) && called('p', a->pool + 0x60'0000, 0x1000, PROT_READ));
    CHECK(called('p', b->pool + 0x70'0000, 0x1000, PROT_READ));
    CHECK(a->mapping_flags[0x500] == 1 && a->mapping_flags[0x600] == 1 && b->mapping_flags[0x700] == 1);
    CHECK(g_counters.code_revokes == 3 && !write_alias_possible(0x20) && g_policy.protected_code_pages.back() == 0x20);

    // A pending RAM range drops every alias of its pages, in every context.
    revoke_pending_ram(0x2'0000, 0x2'1000, {}, nullptr);
    CHECK(!a->mapping_flags[0x500] && !a->mapping_flags[0x600] && !b->mapping_flags[0x700] && !a->alias_head[0x20]);
    CHECK(g_counters.pending_revokes == 3);

    // Contexts that differ only in view bits share an address space: INVLPG reaches both.
    activate_context(b);
    CHECK(map_page(0x80'0000, 0x3'0000, false));
    activate_context(a);
    CHECK(map_page(0x80'0000, 0x3'0000, false));
    invalidate(0x80'0000);
    CHECK(!a->mapping_flags[0x800] && !b->mapping_flags[0x800]);

    // Publish: the slot in the physical slot page, the page mapped into this context's aperture.
    void *const entry = reinterpret_cast<void *>(0xE1);
    void *const fallback = fake_fallback[0];
    void **const physical_slots = reinterpret_cast<void **>(g_dispatch.physical) + dispatch_page_index(0, 0x10) * HOST_DISPATCH_SLOTS_PER_PAGE;
    void **const next_slots = physical_slots + HOST_DISPATCH_SLOTS_PER_PAGE;
    g_calls.clear();
    next_slots[0] = next_slots[HOST_DISPATCH_SLOTS_PER_PAGE - 1] = entry;
    CHECK(host_dispatch_publish(0, 0x40'0124, 0x1'0124, entry, fallback) == a->dispatch);
    CHECK(next_slots[0] == entry && next_slots[HOST_DISPATCH_SLOTS_PER_PAGE - 1] == entry);
    CHECK(physical_slots[HOST_DISPATCH_SLOTS_PER_PAGE - 1] == fallback);
    if constexpr (SLOT_SHIFT < 3) CHECK(!host_dispatch_publish(0, 0x40'0125, 0x1'0125, entry, fallback));
    CHECK(physical_slots[dispatch_slot(0x124)] == entry && physical_slots[dispatch_slot(0x120)] == fallback);
    CHECK(called('m', reinterpret_cast<u8 *>(slot_page(a->dispatch, 0, 0x400)), HOST_DISPATCH_GUEST_PAGE_BYTES, PROT_READ));
    if (whole_pages(slot_page(a->dispatch, 0, 0x400), HOST_DISPATCH_GUEST_PAGE_BYTES))
        CHECK(slot_page(a->dispatch, 0, 0x400)[dispatch_slot(0x124)] == entry);
    CHECK(g_dispatch.live_banks[0x10] == 1 && g_dispatch.linear_binding[dispatch_page_index(0, 0x10)] == 0x400);
    CHECK(g_counters.dispatch_publish_completions == 1 && g_counters.dispatch_slot_updates == 1 &&
          g_policy.publications_noted == 1);
    host_dispatch_publish(0, 0x40'0124, 0x1'0124, entry, fallback);
    CHECK(g_counters.dispatch_same_target == 1);

    // Invalidate: the slot goes back to the fallback.
    host_dispatch_invalidate(0x10);
    CHECK(physical_slots[dispatch_slot(0x124)] == fallback && !g_dispatch.live_banks[0x10] && g_counters.dispatch_invalidates == 1);

    // Alias pages and linear binding: the page is bound to linear page 0x400, so a second linear
    // page gets a private slot page of its own; invalidating the physical page reaches it too.
    void *const second = reinterpret_cast<void *>(0xE2);
    CHECK(host_dispatch_publish(0, 0x40'0124, 0x1'0124, entry, fallback) == a->dispatch);
    g_calls.clear();
    CHECK(host_dispatch_publish(0, 0x90'0454, 0x1'0454, second, fallback) == a->dispatch);
    const u32 alias_key = dispatch_linear_key(0, 0x900);
    CHECK(a->dispatch_alias_pages.contains(alias_key) && g_dispatch.alias_live_pages[0x10] == 1);
    for (const backend_call &c : g_calls)
        if (c.op == 'm' && c.address == reinterpret_cast<u8 *>(slot_page(a->dispatch, 0, 0x900)))
            CHECK(c.fd == -1 && (c.flags & MAP_ANONYMOUS) && c.protection == (PROT_READ | PROT_WRITE));
    if (whole_pages(slot_page(a->dispatch, 0, 0x900), HOST_DISPATCH_GUEST_PAGE_BYTES)) {
        CHECK(slot_page(a->dispatch, 0, 0x900)[dispatch_slot(0x454)] == second);
        host_dispatch_invalidate(0x10);
        CHECK(slot_page(a->dispatch, 0, 0x900)[dispatch_slot(0x454)] == fallback && physical_slots[dispatch_slot(0x124)] == fallback);
        CHECK(!g_dispatch.alias_live_pages[0x10]);
    }

    // Generation reset: every slot page is dropped, and the next publish refills its page.
    const u32 generation = g_dispatch.generation;
    host_dispatch_reset();
    CHECK(g_dispatch.generation == generation + 1 && a->dispatch_pages.empty() && g_counters.dispatch_hard_resets == 1);
    CHECK(g_dispatch.linear_binding[dispatch_page_index(0, 0x10)] == DISPATCH_UNBOUND);
    physical_slots[dispatch_slot(0x200)] = entry;
    CHECK(host_dispatch_publish(0, 0x40'0124, 0x1'0124, entry, fallback) == a->dispatch);
    CHECK(physical_slots[dispatch_slot(0x200)] == fallback && physical_slots[dispatch_slot(0x124)] == entry);
    CHECK(g_dispatch.page_generation[dispatch_page_index(0, 0x10)] == g_dispatch.generation);

    // The slow aperture: a fault anywhere in it maps the fallback page there, read-only.
    u8 *const slow = g_dispatch.slow_aperture + 0x1234 * 8;
    g_calls.clear();
    u32 linear{};
    bool written{};
    CHECK(classify_fault(slow, linear, written) == 1);
    CHECK(called('m', reinterpret_cast<u8 *>(reinterpret_cast<uintptr_t>(slow) & ~uintptr_t{4095}), 4096, PROT_READ));
    CHECK(g_counters.dispatch_fault_maps == 1);
    CHECK(reinterpret_cast<void **>(g_dispatch.fallback_page)[7] == fake_fallback[HOST_DISPATCH_SLOW_BANK]);

    // Window faults: an address inside the window names its linear address and direction; one in
    // the gap after it is not guest memory; one outside every window is not the layer's.
    CHECK(classify_fault(a->pool + 0x40'0124, linear, written, 2) == 2 && linear == 0x40'0124 && written);
    CHECK(classify_fault(a->pool + g_geometry.window_bytes + 16, linear, written, 0) == 3 && linear == UINT32_MAX);
    u8 elsewhere{};
    CHECK(classify_fault(&elsewhere, linear, written, 0) == 0);

    // The RAM write log: an armed page is read-only until its first store, which is logged.
    u64 bits[(1u << 20) / 4096 / 64]{};
    bits[0] = u64{1} << 5;
    g_calls.clear();
    CHECK(write_log_reprotect(bits, 256) && write_log_protected(5 << 12));
    CHECK(called('p', g_backing.ram + 5 * 4096, 4096, PROT_READ));
    jsm::g_ram_write_log.pages.clear();
    CHECK(page_table_write_fault(5 << 12) && !write_log_protected(5 << 12));
    CHECK(jsm::g_ram_write_log.pages == std::vector<size_t>{5}); // told of the store at once
    CHECK(called('p', g_backing.ram + 5 * 4096, 4096, PROT_READ | PROT_WRITE) && g_policy.write_fault_pages.back() == 5);
    u64 fetched[(1u << 20) / 4096 / 64]{};
    CHECK(write_log_fetch(fetched, 256) && fetched[0] == (u64{1} << 5));

    // Edits of many pages held together: forty pages' views taken away in two holds, none outside, each released; the same
    // pages armed for the write log likewise. None held where there is nothing to take.
    activate_context(a);
    for (u32 k = 0; k < 40; ++k) CHECK(map_page(0xB0'0000 + k * 0x1000, 0x8'0000 + k * 0x1000, true));
    g_held = {};
    revoke_pending_ram(0x8'0000, 0xA'8000, {}, nullptr);
    CHECK(!a->mapping_flags[0xB00] && !a->mapping_flags[0xB27]);
    CHECK(!g_held.depth && g_held.taken == 2 && !g_held.outside && g_held.most == 32 * static_cast<int>(1 + HOST_DISPATCH_BACKING_BANKS));
    g_held = {};
    revoke_pending_ram(0x8'0000, 0xA'8000, {}, nullptr);
    CHECK(!g_held.depth && !g_held.taken);
    for (u32 k = 0; k < 40; ++k) CHECK(map_page(0xB0'0000 + k * 0x1000, 0x8'0000 + k * 0x1000, true));
    std::fill(std::begin(bits), std::end(bits), 0);
    for (u32 page = 0x80; page < 0xA8; ++page) bits[page >> 6] |= u64{1} << (page & 63);
    g_held = {};
    CHECK(write_log_reprotect(bits, 256) && write_log_protected(0x80 << 12) && write_log_protected(0xA7 << 12));
    CHECK(a->mapping_flags[0xB00] == 1 && a->mapping_flags[0xB27] == 1);
    CHECK(!g_held.depth && g_held.taken == 2 && !g_held.outside);

    // A context dropped entirely: every mapping revoked, a new token, the policy told.
    const u32 token = b->token;
    const u32 dropped = g_policy.contexts_dropped;
    activate_context(b);
    CHECK(map_page(0xA0'0000, 0x4'0000, true));
    invalidate_context(b);
    CHECK(!b->mapping_flags[0xA00] && !b->mapped_linear_pages && b->token != token && g_policy.contexts_dropped == dropped + 1);
    CHECK(g_policy.token == b->token);

    // Several vCPUs: each its own current context and mirrors; a context is shared by key.
    if constexpr (VCPUS > 1) {
        activate_context(a);
        bind_vcpu(1);
        CHECK(vcpu().current == nullptr && vcpu().physical_page == nullptr);
        activate_context(b);
        CHECK(vcpu().current == b && vcpu().window_pool == b->pool && vcpu().physical_page == b->physical_page &&
              vcpu().mapping_flags == b->mapping_flags);
        bind_vcpu(2);
        activate_context(a);
        CHECK(vcpu().current == a && vcpu().mapping_flags == a->mapping_flags);
        bind_vcpu(0);
        CHECK(vcpu().current == a && vcpu().window_pool == a->pool && vcpu().physical_page == a->physical_page);
        bind_vcpu(1);
        CHECK(vcpu().current == b);
        bind_vcpu(0);
        window_context *const both[2] = {a, b};
        const u64 first = storm(both, 0x5EED, true), again = storm(both, 0x5EED, true);
        CHECK(first == again);
        (void)storm(both, 0xF2EE, false);
        const layer_guard held;
        activate_context(a);
    }

    (void)initial;
    teardown();
    CHECK(!g_backing.machine && g_policy.teardowns == 1 && g_policy.token == 0);
    // Every reservation is given back, though the fake backend, which keeps its reservations as a
    // resident one does, is still installed: the address space is what it was before setup (three
    // contexts had held some 400 GiB).
    if (virtual_bytes() >= reserved_before + (u64{1} << 30))
        std::fprintf(stderr, "host-memory layer: %llu GiB still reserved after teardown\n",
                     static_cast<unsigned long long>((virtual_bytes() - reserved_before) >> 30));
    CHECK(virtual_bytes() < reserved_before + (u64{1} << 30));

    // No old RAM: the RAM starts zeroed, without a copy (after a first machine whose RAM was not).
    if (!setup(machine, nullptr, static_cast<u32>(old_ram.size()), &ram, &read, &write, &physical)) {
        std::fprintf(stderr, "host-memory layer: setup with no old RAM failed\n");
        return 1;
    }
    bool zeroed = ram != nullptr;
    for (size_t n = 0; zeroed && n < old_ram.size(); n++) zeroed = ram[n] == 0;
    CHECK(zeroed && g_policy.setups == 2);
    teardown();
    CHECK(!g_backing.machine && g_policy.teardowns == 2);
    if (g_failures) return 1;
    std::printf("host-memory layer (slot shift %u, %u vCPU%s): contexts, windows, aliases, code pages, publications, alias pages, "
                "generations, the slow aperture, faults and the write log as expected, with a fake guest and backend\n",
                SLOT_SHIFT, VCPUS, VCPUS == 1 ? "" : "s");
    return 0;
}

}

int main() { return layer_test::run(); }

#else

int main() {
    std::printf("host-memory layer: this host maps through its hypervisor backend only; nothing to test\n");
    return 0;
}

#endif
