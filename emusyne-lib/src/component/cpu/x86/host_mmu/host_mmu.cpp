#include "host_mmu.h"
#include "helpers/console_diagnostics.h"
#include "runs.h"
#include "protection.h"
#include "backend.h"

#include "client.h"
#if defined(EMUSYNE_X64_PARA)
#include "component/cpu/x86/native/common/recovery_exception.h"
#endif

#if (defined(__aarch64__) && (defined(__APPLE__) || defined(__linux__))) || \
    (defined(__x86_64__) && (defined(__linux__) || defined(_WIN32)))

#if defined(_WIN32)
#include "win32.h"
#else
#include <sys/mman.h>
#if defined(__x86_64__) && defined(__linux__) // TEMP: say_fault_context
#include <dlfcn.h>
#include <execinfo.h>
#include <sys/uio.h>
#include <unistd.h>
#endif
#include <pthread.h>
#include <signal.h>
#include <unistd.h>
#include <fcntl.h>
#endif
#include <algorithm>
#include <atomic>
#include <bitset>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <unordered_map>
#include <memory>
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

namespace X86::host_mmu {

struct backing_state {
    client bound_client{};
    client *machine{};
    mapping_backend backend{};
    void *(*window_reserver)(size_t){};
    u8 *ram{};
    u8 *host_ram{};
    u8 *lfb{};
    u64 ram_bytes{};
    u64 lfb_bytes{};
    u64 lfb_file_offset{};
    i32 ram_fd{-1};
    detail::ram_protection protection;
};
static backing_state g_backing;

bool prepare_resident_layout(void *(*reserve)(size_t)) {
    if (g_backing.machine || !reserve) return false;
    g_backing.window_reserver = reserve;
    return true;
}

static void *map_memory(void *address, size_t bytes, i32 prot, i32 flags, i32 fd, u64 offset) {
    if (g_backing.backend.map)
        return g_backing.backend.map(g_backing.backend.opaque, address, bytes, prot, flags,
                                      fd, static_cast<u64>(offset));
    if (g_backing.window_reserver && !address && prot == PROT_NONE && fd == -1 &&
        (flags & MAP_ANON) && !(flags & MAP_FIXED)) return g_backing.window_reserver(bytes);
#if defined(_WIN32)
    return win32::map(address, bytes, prot, flags, fd, offset);
#else
    return ::mmap(address, bytes, prot, flags, fd, static_cast<off_t>(offset));
#endif
}

static i32 protect_memory(void *address, size_t bytes, i32 prot) {
    if (g_backing.backend.protect)
        return g_backing.backend.protect(g_backing.backend.opaque, address, bytes, prot);
#if defined(_WIN32)
    return win32::protect(address, bytes, prot);
#else
    return ::mprotect(address, bytes, prot);
#endif
}

static i32 unmap_memory(void *address, size_t bytes) {
    if (g_backing.backend.unmap)
        return g_backing.backend.unmap(g_backing.backend.opaque, address, bytes);
#if defined(_WIN32)
    return win32::unmap(address, bytes);
#else
    return ::munmap(address, bytes);
#endif
}

static void close_backing(i32 fd) {
#if defined(_WIN32)
    win32::close_backing(fd);
#else
    ::close(fd);
#endif
}

struct window_context;
struct policy_context_set {
    u32 *pte_address{};
    u8 *translation_permissions{};
};
struct context_set : policy_context_set {
    std::vector<window_context *> all;
    window_context *current{};
    u32 token_clock{};
    u64 clock{};
    u8 *window_pool{};
    u8 *read_window{};
    u8 *write_window{};
    u32 *physical_page{};
    u32 *mapped_linear_page{};
    u8 *mapping_flags{};
    u8 *listed_page{};
    u32 mapped_linear_pages{};
    u32 *alias_head{}, *alias_next{}, *alias_prev{}, *alias_listed{};
    std::vector<u8> write_alias_possible;
};
static context_set g_context_set;
#if defined(PC_CI_SUPERVISOR_WINDOWS)
static constexpr u32 WINDOW_VIEWS = 5;
static constexpr u8 WRITE_VIEWS = 2 | 8 | 16;
#else
static constexpr u32 WINDOW_VIEWS = 2;
static constexpr u8 WRITE_VIEWS = 2;
#endif
static constexpr u8 ALL_VIEWS = (1u << WINDOW_VIEWS) - 1;
#if defined(PC_PARA_VIEWS)
static constexpr u32 PARA_VIEWS = X86::host_mmu_para_views;
static constexpr u8 para_read_bit[PARA_VIEWS]{1, 4, 4}, para_write_bit[PARA_VIEWS]{2, 8, 16};
#else
static constexpr u32 PARA_VIEWS = 0;
#endif
static constexpr u8 write_probe_alias = 0x20u;
static_assert(WINDOW_VIEWS <= 5, "write_probe_alias sits above the window-view bits");
struct policy_counters {
    u64 flushes{}, bails{};
    u64 page_table_write_faults{}, internal_ad_releases{};
    u64 fetch_a_watches{}, fetch_a_write_faults{};
    u64 bail_kinds[7]{};
    u32 device_bails[2][0x10000]{};
    u64 fault_outcomes[static_cast<u8>(fault_outcome::count)]{};
    u64 code_stores[6]{};
    u64 code_store_undescribed_op[0x200]{};
    u64 code_store_undescribed_origin[4]{};
    u64 dispatch_fetch_a_retires{};
    u64 context_switches{}, context_hits{}, context_misses{};
    u64 context_directory_invalidations{}, context_table_invalidations{};
    u64 context_mutation_invalidations{}, context_mutation_pages{};
    u64 context_suffix_invalidations{};
};
struct host_mmu_counters : policy_counters {
    u64 pending_revokes{}, pending_settles{}, pending_write_revokes{};
#if defined(PC_MEMORY_TIMING)
    u64 pressure_new_live_maps{};
#endif
    u64 read_maps{}, write_maps{}, flush_ranges{};
    u64 faults{}, map_calls{}, batched_pages{};
    u64 invlpgs{};
    u32 largest_batch{};
    u64 mprotect_fallbacks{}, code_revokes{};
    u64 dispatch_fetch_a_parks{}, dispatch_fetch_a_unparks{};
    u64 dispatch_fault_maps{}, dispatch_page_maps{};
    u64 dispatch_publish_requests{};
    u64 dispatch_publish_completions{};
    u64 dispatch_slot_updates{};
    u64 dispatch_same_target{};
    u64 dispatch_invalidates{}, dispatch_alias_page_maps{};
    u64 dispatch_explicit_invalidates{}, dispatch_code_invalidates[4]{};
    u64 dispatch_global_invalidates{}, dispatch_hard_resets{};
    u64 dispatch_bank_invalidates{}, dispatch_bank_pages{}, dispatch_bank_slots{};
    u64 write_log_protections{}, write_log_stores{};
};
static host_mmu_counters g_counters;
struct fetch_a_watch {
    u8 *page{};
    std::vector<std::vector<u32>> dependents;
};
static fetch_a_watch g_fetch_a;
struct policy_geometry {
#if defined(PC_PARA_VIEWS)
    bool zero_view{};
    u32 zero_para{~0u};
#endif
};
struct window_geometry : policy_geometry {
    u64 window_bytes{};
    u64 window_span{};
    u64 window_pool_bytes{};
    size_t window_leading_guard{};
};
static window_geometry g_geometry;
static void *reserve_window_pool() {
    void *allocation = map_memory(nullptr, g_geometry.window_pool_bytes + g_geometry.window_leading_guard,
                               PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
    return allocation == MAP_FAILED ? allocation : static_cast<u8 *>(allocation) + g_geometry.window_leading_guard;
}

static void release_window_pool(void *pool) {
    unmap_memory(static_cast<u8 *>(pool) - g_geometry.window_leading_guard,
                 g_geometry.window_pool_bytes + g_geometry.window_leading_guard);
}

struct fault_hooks {
#if !defined(_WIN32)
    struct sigaction old_segv{}, old_bus{};
#endif
    std::atomic<const u8 *> checkpoint_page{};
    std::atomic<checkpoint_handler> checkpoint_callback{};
    std::atomic<void *> checkpoint_opaque{};
};
static fault_hooks g_fault_hooks;
struct string_store_run {
    u32 page, stores;
    bool released;
    u8 quiet;
};
static std::array<string_store_run, 64> g_string_runs{};
static string_store_run &string_run_slot(u32 page) {
    return g_string_runs[(page ^ (page >> 6)) & 63];
}

static constexpr u64 HOST_DISPATCH_APERTURE_BYTES = 1ull << 35;
static constexpr u32 HOST_DISPATCH_JIT_BANKS = X86::NATIVE_HOST_DISPATCH_BANKS;
static constexpr u32 HOST_DISPATCH_BANKS = HOST_DISPATCH_JIT_BANKS + 1;
static constexpr u32 HOST_DISPATCH_BACKING_BANKS = HOST_DISPATCH_JIT_BANKS;
static constexpr u32 HOST_DISPATCH_FALLBACK_PAGES = 1;
static constexpr u64 HOST_DISPATCH_TOTAL_BYTES =
    HOST_DISPATCH_APERTURE_BYTES * HOST_DISPATCH_BACKING_BANKS;
static constexpr size_t HOST_DISPATCH_GUEST_PAGE_BYTES = 4096 * sizeof(void *);
static constexpr u8 HOST_DISPATCH_SLOW_BANK = X86::NATIVE_HOST_DISPATCH_SLOW_BANK;
static constexpr u8 CODE_WRITE_BEGIN = X86::HOST_DISPATCH_CODE_WRITE_BEGIN;
static constexpr u8 CODE_WRITE_CANCEL = X86::HOST_DISPATCH_CODE_WRITE_CANCEL;
static constexpr u8 CODE_WRITE_REARM = X86::HOST_DISPATCH_CODE_WRITE_REARM;
static constexpr u64 CONTEXT_SPACE_MASK = ~client::permission_view_mask;
#if defined(EMUSYNE_X64_PARA)
static constexpr bool WINDOW_LEADING_GUARD = true;
static constexpr bool DISPATCH_PROOF_ENTRY = true;
#else
static constexpr bool WINDOW_LEADING_GUARD = false;
static constexpr bool DISPATCH_PROOF_ENTRY = false;
#endif
using validation_state = X86::host_dispatch_validation_state;
using validation_chain = X86::host_dispatch_validation_chain;
#if !defined(_WIN32)
static constexpr std::atomic<u64> &fault_handler_thread = X86::host_fault_handler_thread;
#endif
struct window_context;
struct dispatch_suffix_dependency;
struct dispatch_publication {
    u16 offset{};
    u32 end{};
    void *entry{};
    void *validation{};
    u32 *owner_version{};
    u8 *owner_rearm{};
    std::shared_ptr<validation_state> proof;
    std::shared_ptr<dispatch_suffix_dependency> suffix;
    bool requires_validation() const {
        return proof->primary_invalid || proof->suffix_invalid;
    }
};
struct dispatch_parked_page {
    u32 generation{}, binding{};
    std::vector<u32> pending;
    std::vector<dispatch_publication> records;
};
struct dispatch_state {
    bool enabled{};
    size_t fallback_bytes{};
    u64 file_offset{}, bytes{}, fallback_file_offset{};
    u8 *physical{}, *fallback_page{};
    u8 *slow_aperture{};
    void *fallback[HOST_DISPATCH_BANKS]{};
#if defined(_WIN32)
    std::vector<u8> chunk_committed;
    bool commit_reported{};
#endif
    u32 generation{1};
    std::vector<u32> page_generation;
    std::vector<u32> linear_binding;
    std::vector<u8> live_banks;
    std::vector<u32> alias_live_pages;
    std::unordered_map<u32, std::vector<dispatch_suffix_dependency *>> suffix_physical;
    std::unordered_map<u32, std::vector<dispatch_suffix_dependency *>> suffix_linear;
    std::unordered_map<u32, std::vector<dispatch_publication>> published_slots;
    std::unordered_map<u32, dispatch_parked_page> parked;
    std::vector<u8> code_write_quarantine;
};
static dispatch_state g_dispatch;
static inline void *load_dispatch_fallback(u8 bank) {
    return __atomic_load_n(&g_dispatch.fallback[bank], __ATOMIC_ACQUIRE);
}

static inline void store_dispatch_fallback(u8 bank, void *value) {
    __atomic_store_n(&g_dispatch.fallback[bank], value, __ATOMIC_RELEASE);
}
#if defined(_WIN32)
static constexpr u64 DISPATCH_COMMIT_CHUNK = 2ull << 20;
enum : u8 { dispatch_chunk_reserved, dispatch_chunk_committed, dispatch_chunk_refused };
static bool commit_dispatch_page(u32 index) {
    const u64 begin = static_cast<u64>(index) * HOST_DISPATCH_GUEST_PAGE_BYTES;
    const u64 chunk = begin / DISPATCH_COMMIT_CHUNK;
    if (chunk >= g_dispatch.chunk_committed.size()) return false;
    if (g_dispatch.chunk_committed[chunk] != dispatch_chunk_reserved)
        return g_dispatch.chunk_committed[chunk] == dispatch_chunk_committed;
    const u64 start = chunk * DISPATCH_COMMIT_CHUNK;
    void *const at = g_dispatch.physical + start;
    const auto bytes = static_cast<size_t>(
        std::min(DISPATCH_COMMIT_CHUNK, g_dispatch.bytes * HOST_DISPATCH_BACKING_BANKS - start));
    const i32 error = g_backing.backend.commit
        ? g_backing.backend.commit(g_backing.backend.opaque, at, bytes) : win32::commit(at, bytes);
    if (error) {
        if (!g_dispatch.commit_reported) win32::report_commit_failure(at, bytes, error);
        g_dispatch.commit_reported = true;
        g_dispatch.chunk_committed[chunk] = dispatch_chunk_refused;
        return false;
    }
    g_dispatch.chunk_committed[chunk] = dispatch_chunk_committed;
    return true;
}
#else
static bool commit_dispatch_page(u32) { return true; }
#endif
struct dispatch_suffix_dependency {
    u32 physical{}, linear{}, begin{}, end{};
    window_context *context{};
    void **slot{};
    void *validation{};
    size_t physical_pos{}, linear_pos{};
    bool physical_registered{}, linear_registered{};
    validation_state *proof{};
    std::unique_ptr<dispatch_suffix_dependency> next;

    void register_indices() {
        auto &p = g_dispatch.suffix_physical[physical];
        physical_pos = p.size();
        p.push_back(this);
        physical_registered = true;
        auto &l = g_dispatch.suffix_linear[linear];
        linear_pos = l.size();
        l.push_back(this);
        linear_registered = true;
    }

    ~dispatch_suffix_dependency() {
        const auto remove = [this](auto &index, u32 key, size_t pos, bool physical_index) {
            auto found = index.find(key);
            assert(found != index.end());
            auto &v = found->second;
            assert(pos < v.size() && v[pos] == this);
            v[pos] = v.back();
            if (physical_index) v[pos]->physical_pos = pos;
            else v[pos]->linear_pos = pos;
            v.pop_back();
            if (v.empty()) index.erase(found);
        };
        if (physical_registered) remove(g_dispatch.suffix_physical, physical, physical_pos, true);
        if (linear_registered) remove(g_dispatch.suffix_linear, linear, linear_pos, false);
    }

    void invalidate() {
        proof->suffix_invalid = 1;
        __atomic_store_n(slot, validation, __ATOMIC_RELEASE);
    }
};
static void host_dispatch_park_fetch_a(u32 physical_page, u32 structure_page);
static void host_dispatch_unpark_fetch_a(u32 physical_page, u32 structure_page);
static constexpr u32 DISPATCH_UNBOUND = 0xFFFF'FFFFu;
static u32 dispatch_ram_pages() {
    return static_cast<u32>(g_dispatch.bytes / HOST_DISPATCH_GUEST_PAGE_BYTES);
}

static u32 dispatch_page_index(u8 bank, u32 physical_page) {
    return static_cast<u32>(bank) * dispatch_ram_pages() + physical_page;
}

static u32 dispatch_linear_key(u8 bank, u32 linear_page) {
    return (static_cast<u32>(bank) << 20) | linear_page;
}

static u8 dispatch_key_bank(u32 key) { return static_cast<u8>(key >> 20); }
static u32 dispatch_key_linear(u32 key) { return key & ((1u << 20) - 1); }
struct policy_context {
    u32 *pte_address{};
    u8 *translation_permissions{};
    u32 pde[1024]{};
    bool pde_valid{};
    u8 *table_page{};
    u32 *table_list{};
    u32 table_pages{};
    struct region_structures {
        u32 page[2]{};
        u8 count{};
    };
    std::array<region_structures, 1024> regions{};
    bool page_tables_mutated{};
    std::vector<u32> mutated_tables;
    std::unordered_map<u32, u32> dispatch_fetch_table;
    bool unknown_fetch_tables{};
    std::array<region_structures, 1024> fetch_regions{};
};
struct window_context : policy_context {
    u64 key{~0ull};
    u32 token{};
    u8 *pool{}, *read{}, *write{};
    u32 *physical_page{}, *mapped_linear_page{};
    u8 *mapping_flags{}, *listed_page{};
    u32 *alias_head{}, *alias_next{}, *alias_prev{}, *alias_listed{};
    u32 mapped_linear_pages{};
    u64 last_use{};
    u8 *dispatch{};
    std::unordered_map<u32, u32> dispatch_pages;
    struct dispatch_alias_page {
        u32 physical_page{};
        std::vector<dispatch_publication> published;
    };
    std::unordered_map<u32, dispatch_alias_page> dispatch_alias_pages;
};
static constexpr u32 PHYSICAL_PAGE_BIAS = 1;
static constexpr u8 MAPPING_FLAG_READ_VIEW = 1;
static constexpr u8 MAPPING_FLAG_WRITE_VIEW = 2;
static_assert(std::is_same_v<decltype(window_context::physical_page), u32 *> && PHYSICAL_PAGE_BIAS == 1,
              "the AArch64 validator loads physical_page[] with ldar w and subtracts 1");
static_assert(std::is_same_v<decltype(window_context::mapping_flags), u8 *>,
              "the MIR miss path loads mapping_flags[] as a byte");
static_assert((ALL_VIEWS & ~WRITE_VIEWS & MAPPING_FLAG_READ_VIEW) != 0 &&
                  (WRITE_VIEWS & MAPPING_FLAG_WRITE_VIEW) != 0 &&
                  (write_probe_alias & (MAPPING_FLAG_READ_VIEW | MAPPING_FLAG_WRITE_VIEW)) == 0,
              "the MIR miss path tests mapping_flags bit 1 for a load and bit 2 for a store");
#if defined(PC_PARA_VIEWS)
static_assert(para_read_bit[0] == MAPPING_FLAG_READ_VIEW && para_write_bit[0] == MAPPING_FLAG_WRITE_VIEW,
              "the first para view's flags are the read and write view's");
#endif
static_assert(HOST_DISPATCH_APERTURE_BYTES == X86::NATIVE_HOST_DISPATCH_BANK_BYTES,
              "the CPU selects a bank at context aperture + bank * NATIVE_HOST_DISPATCH_BANK_BYTES");
static_assert(sizeof(void *) == 8 && HOST_DISPATCH_GUEST_PAGE_BYTES == 4096 * 8 &&
                  HOST_DISPATCH_APERTURE_BYTES == (1ull << 32) * 8,
              "emitted dispatch loads the slot at aperture + linear * 8 for every 32-bit linear address");
static_assert(HOST_DISPATCH_BANKS <= 8 * sizeof(decltype(g_dispatch.live_banks)::value_type),
              "the live-bank mask holds a bit per bank");
static_assert(X86::NATIVE_HOST_DISPATCH_SLOW_BANK < HOST_DISPATCH_BANKS,
              "the slow aperture has a fallback slot");
static_assert(offsetof(X86::host_dispatch_validation_state, next) == 0 &&
                  offsetof(X86::host_dispatch_validation_state, chain) == 8 &&
                  offsetof(X86::host_dispatch_validation_state, slot) == 16 &&
                  offsetof(X86::host_dispatch_validation_state, entry) == 24 &&
                  offsetof(X86::host_dispatch_validation_state, context) == 32 &&
                  offsetof(X86::host_dispatch_validation_state, linear) == 40 &&
                  offsetof(X86::host_dispatch_validation_state, bank) == 44 &&
                  offsetof(X86::host_dispatch_validation_state, primary_invalid) == 45 &&
                  offsetof(X86::host_dispatch_validation_state, suffix_invalid) == 46 &&
                  offsetof(X86::host_dispatch_validation_state, rearm) == 47 &&
                  sizeof(X86::host_dispatch_validation_state) == 48,
              "the AArch64 validator walks validation records at these offsets");
static void note_region_structure(window_context::region_structures &region, u32 structure_page) {
    if (region.count > 2) return;
    for (u8 n = 0; n < region.count; ++n)
        if (region.page[n] == structure_page) return;
    if (region.count < 2) region.page[region.count] = structure_page;
    ++region.count;
}

static bool region_names(const window_context::region_structures &region, u32 structure_page) {
    if (region.count > 2) return true;
    for (u8 n = 0; n < region.count; ++n)
        if (region.page[n] == structure_page) return true;
    return false;
}
static void untrack_context_tables(window_context *context);
static u32 ram_page_count();

static bool policy_allocate_arrays(policy_context &context) {
    context.pte_address = static_cast<u32 *>(calloc(1u << 20, sizeof(u32)));
    context.translation_permissions = static_cast<u8 *>(calloc(1u << 20, sizeof(u8)));
    context.table_page = static_cast<u8 *>(calloc(ram_page_count(), sizeof(u8)));
    context.table_list = static_cast<u32 *>(malloc(ram_page_count() * sizeof(u32)));
    return context.pte_address && context.translation_permissions && context.table_page && context.table_list;
}

static void policy_free_arrays(policy_context &context) {
    free(context.table_list);
    free(context.table_page);
    free(context.translation_permissions);
    free(context.pte_address);
}

static void policy_context_published(u32 token, u64 key, u8 *dispatch, u8 *slow);
static bool policy_revoke_views(u8 *pool, u64 offset, size_t length, u8 flags);
static void *policy_dispatch_fallback(u8 bank);

static void policy_page_cleared(window_context *context, u32 linear_page) {
    if (context->translation_permissions) context->translation_permissions[linear_page] = 0;
}

static void policy_dispatch_page_dropped(window_context *context, u32 linear_page) {
    context->dispatch_fetch_table.erase(linear_page);
}

static void policy_dispatch_dropped(window_context *context) {
    context->dispatch_fetch_table.clear();
    context->unknown_fetch_tables = false;
    context->fetch_regions.fill({});
}

static void policy_mappings_dropped(window_context *context) {
    context->regions.fill({});
}

static void policy_context_dropped(window_context *context) {
    untrack_context_tables(context);
    context->mutated_tables.clear();
}

static void policy_page_mapped(u32 linear_page) {
    if (g_context_set.current && g_context_set.translation_permissions && (g_context_set.translation_permissions[linear_page] & 0x80u))
        note_region_structure(g_context_set.current->regions[linear_page >> 10], g_context_set.pte_address[linear_page] >> 12);
}

static void policy_code_page_protecting(u32 physical_page) {
    if (auto &slot = string_run_slot(physical_page);
        slot.page == physical_page + 1 && slot.released && ++slot.quiet >= 4)
        slot = {};
}
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG

static void policy_context_dropping(window_context *context) {
    const u32 watched_page = X86::mmu_watch::config().page;
    if (watched_page < (1u << 20) && context->mapping_flags[watched_page])
        X86::mmu_watch::note("context-revoke", watched_page << 12,
            (context->physical_page[watched_page] - 1) << 12, 0,
            context->pte_address ? context->pte_address[watched_page] : 0,
            context->translation_permissions ? context->translation_permissions[watched_page] : 0,
            context->mapping_flags[watched_page], g_backing.machine->ticks(g_backing.machine->cpu),
            g_backing.machine->eip(g_backing.machine->cpu), false);
}

static void policy_page_published(u32 linear_page, u32 mapped_physical_page, u8 alias) {
    X86::mmu_watch::note(alias == write_probe_alias ? "map-write-probe" :
                         (alias & WRITE_VIEWS) ? "map-write" : "map-read",
        linear_page << 12, mapped_physical_page << 12, 0,
        g_context_set.pte_address ? g_context_set.pte_address[linear_page] : 0,
        g_context_set.translation_permissions ? g_context_set.translation_permissions[linear_page] : 0,
        g_context_set.mapping_flags[linear_page], g_backing.machine->ticks(g_backing.machine->cpu),
        g_backing.machine->eip(g_backing.machine->cpu), false);
}
#endif

static void clear_dispatch_alias_publications(window_context::dispatch_alias_page &alias) {
    if (alias.published.empty()) return;
    alias.published.clear();
    assert(alias.physical_page < g_dispatch.alias_live_pages.size() &&
           g_dispatch.alias_live_pages[alias.physical_page]);
    --g_dispatch.alias_live_pages[alias.physical_page];
}

static void erase_dispatch_alias_page(window_context *context, u32 key) {
    auto found = context->dispatch_alias_pages.find(key);
    if (found == context->dispatch_alias_pages.end()) return;
    clear_dispatch_alias_publications(found->second);
    context->dispatch_alias_pages.erase(found);
}

static void clear_dispatch_alias_pages(window_context *context) {
    for (auto &[key, alias] : context->dispatch_alias_pages) {
        clear_dispatch_alias_publications(alias);
    }
    context->dispatch_alias_pages.clear();
}
struct table_tracking {
    u16 *cached_table_refs{};
};
static table_tracking g_tables;
static bool write_alias_possible(u32 page) {
    return page >= g_context_set.write_alias_possible.size() || g_context_set.write_alias_possible[page];
}

static void write_aliases_revoked(u32 page) {
    if (page < g_context_set.write_alias_possible.size()) g_context_set.write_alias_possible[page] = 0;
}

struct write_log_state {
    std::vector<u8> protected_page;
    std::vector<u64> written;
#if !defined(_WIN32)
    u64 thread{};
    std::unique_ptr<std::atomic<u64>[]> foreign;
    std::atomic<bool> foreign_any{};
#endif
};
static write_log_state g_write_log;
static bool write_log_protected_page(u32 page) {
    return page < g_write_log.protected_page.size() && g_write_log.protected_page[page];
}
#if !defined(_WIN32)
static u64 this_thread_id() {
    const pthread_t self = pthread_self();
    u64 id{};
    std::memcpy(&id, &self, std::min(sizeof id, sizeof self));
    return id;
}

static bool foreign_protected_store(u32 page) {
    if (!g_backing.host_ram || !g_write_log.thread || !g_write_log.foreign || page >= g_write_log.protected_page.size() ||
        this_thread_id() == g_write_log.thread ||
        g_backing.protection.held(page, detail::ram_protection::table | detail::ram_protection::fetch_a))
        return false;
    if (protect_memory(g_backing.ram + (static_cast<u64>(page) << 12), static_cast<size_t>(1) << 12,
                       PROT_READ | PROT_WRITE) != 0)
        return false;
    g_write_log.foreign[page >> 6].fetch_or(u64{1} << (page & 63), std::memory_order_release);
    g_write_log.foreign_any.store(true, std::memory_order_release);
    static std::atomic<bool> said{};
    if (!said.exchange(true))
        std::fprintf(stderr, "[pc-hostmmu] a store from another thread reached RAM page %05x, which the RAM write "
                             "log armed: that writer must store through the host view (every watched range "
                             "hashes again)\n", page);
    return true;
}
#endif
static void write_log_store(u32 page, bool open_primary) {
    g_write_log.protected_page[page] = 0;
    const bool last = g_backing.protection.release(page, detail::ram_protection::write_log);
    g_write_log.written[page >> 6] |= u64{1} << (page & 63);
    g_counters.write_log_stores++;
    if (open_primary && last)
        (void)protect_memory(g_backing.ram + (static_cast<u64>(page) << 12), static_cast<size_t>(1) << 12,
                             PROT_READ | PROT_WRITE);
}


bool install_mapping_backend(const mapping_backend &backend) {
    if (!g_backing.machine || g_backing.backend.map || !backend.backing || !backend.window ||
        !backend.map || !backend.protect || !backend.unmap || g_context_set.mapped_linear_pages)
        return false;
    for (auto *context : g_context_set.all) {
        if (context->mapped_linear_pages) return false;
        if (!context->dispatch_pages.empty()) return false;
    }
    if (!backend.backing(backend.opaque, g_backing.ram_fd, 0, g_backing.ram, g_backing.ram_bytes) ||
        (g_backing.lfb_bytes && !backend.backing(backend.opaque, g_backing.ram_fd, g_backing.lfb_file_offset, g_backing.lfb, g_backing.lfb_bytes)))
        return false;
    if (g_dispatch.enabled &&
        (!backend.backing(backend.opaque, g_backing.ram_fd, g_dispatch.file_offset,
                          g_dispatch.physical, g_dispatch.bytes * HOST_DISPATCH_BACKING_BANKS) ||
         !backend.backing(backend.opaque, g_backing.ram_fd, g_dispatch.fallback_file_offset,
                          g_dispatch.fallback_page, g_dispatch.fallback_bytes)))
        return false;
    if (g_dispatch.slow_aperture &&
        !backend.window(backend.opaque, g_dispatch.slow_aperture, HOST_DISPATCH_APERTURE_BYTES))
        return false;
    for (auto *context : g_context_set.all) {
        if (!backend.window(backend.opaque, context->pool - g_geometry.window_leading_guard,
                            g_geometry.window_pool_bytes + g_geometry.window_leading_guard)) return false;
        if (context->dispatch &&
            !backend.window(backend.opaque, context->dispatch, HOST_DISPATCH_TOTAL_BYTES)) return false;
    }
    g_backing.backend = backend;
    return true;
}

void remove_mapping_backend() { g_backing.backend = {}; }

#if defined(PC_CODE_WRITE_PROFILE)
struct code_fault_frame_sample {
    u64 faults{}, unique_pages{}, decoded_span{}, offspan{};
};
static code_fault_frame_sample g_code_fault_frame_current{};
static std::vector<code_fault_frame_sample> g_code_fault_frames;
static std::vector<u32> g_code_fault_frame_stamp;
static u32 g_code_fault_frame_epoch{1};
#endif

static u32 next_context_token() {
    if (++g_context_set.token_clock == 0) ++g_context_set.token_clock;
    return g_context_set.token_clock;
}

static void publish_context_token(window_context *context) {
    if (!g_backing.machine) return;
    u8 *dispatch{}, *slow{};
    dispatch = g_dispatch.enabled && context ? context->dispatch : nullptr;
    slow = g_dispatch.enabled ? g_dispatch.slow_aperture : nullptr;
    policy_context_published(context ? context->token : 0, context ? context->key : 0, dispatch, slow);
}

static void revoke(void *address, size_t length) {
    if (g_backing.backend.unmap) {
        if (g_backing.backend.unmap(g_backing.backend.opaque, address, length)) std::abort();
        return;
    }
    if (protect_memory(address, length, PROT_NONE) == 0) return;
    g_counters.mprotect_fallbacks++;
    map_memory(address, length, PROT_NONE,
         MAP_ANONYMOUS | MAP_PRIVATE | MAP_FIXED, -1, 0);
}

#if defined(PC_PARA_VIEWS)
// the host's shared user and hypervisor pages: 0x7FFE0000, 0x7FFE8000
static constexpr u64 zero_view_bytes = 1ull << 32;
static bool zero_excluded(u64 page) { return page == 0x7ffe0 || page == 0x7ffe8; }
static bool zero_active() { return g_geometry.zero_view && g_backing.backend.map; }

template<class F> static void zero_ranges(u64 offset, u64 length, F &&fn) {
    const u64 end = std::min(offset + length, zero_view_bytes);
    for (u64 at = offset; at < end;) {
        if (zero_excluded(at >> 12)) { at = (at & ~u64{0xfff}) + 4096; continue; }
        u64 stop = end;
        for (const u64 page : {u64{0x7ffe0}, u64{0x7ffe8}})
            if ((page << 12) > at && (page << 12) < stop) stop = page << 12;
        fn(at, stop - at);
        at = stop;
    }
}

static u32 current_para_view() {
    const u32 write = g_backing.machine->projection(g_backing.machine->cpu, true);
    return write == 3 ? 1 : write == 4 ? 2 : 0;
}

static void zero_flush() {
    zero_ranges(0, zero_view_bytes, [](u64 at, u64 bytes) { revoke(reinterpret_cast<void *>(at), bytes); });
}

void zero_reproject() {
    if (!zero_active()) return;
    const u32 current = current_para_view();
    if (current == g_geometry.zero_para) return;
    zero_flush();
    g_geometry.zero_para = current;
}
#endif
static bool policy_revoke_views([[maybe_unused]] u8 *pool, [[maybe_unused]] u64 offset,
                               [[maybe_unused]] size_t length, [[maybe_unused]] u8 flags) {
#if defined(PC_PARA_VIEWS)
    for (u32 view = 0; !zero_active() && view < PARA_VIEWS; ++view) {
        u8 *const para = pool + X86::host_mmu_para_view_offset(g_geometry.window_span, view) + offset;
        if (flags & para_read_bit[view]) revoke(para, length);
        else if ((flags & para_write_bit[view]) && protect_memory(para, length, PROT_READ)) std::abort();
    }
    if (zero_active() && pool == g_context_set.window_pool && g_geometry.zero_para < PARA_VIEWS) {
        if (flags & para_read_bit[g_geometry.zero_para])
            zero_ranges(offset, length, [](u64 at, u64 bytes) { revoke(reinterpret_cast<void *>(at), bytes); });
        else if (flags & para_write_bit[g_geometry.zero_para])
            zero_ranges(offset, length, [](u64 at, u64 bytes) {
                if (protect_memory(reinterpret_cast<void *>(at), bytes, PROT_READ)) std::abort();
            });
    }
    return true;
#else
    return false;
#endif
}

static void revoke_views(u8 *pool, u64 offset, size_t length, u8 flags) {
    if (policy_revoke_views(pool, offset, length, flags)) return;
    if (flags & 1) revoke(pool + offset, length);
    else if ((flags & WRITE_VIEWS) && protect_memory(pool + offset, length, PROT_READ)) std::abort();
}
#if defined(PC_PARA_VIEWS)
static bool map_para_views(u32 view, u32 linear, u64 offset, u32 count) {
    const u32 supervisor = g_backing.machine->projection(g_backing.machine->cpu, true) == 3 ? 1 : 2;
    zero_reproject();
    for (u32 para = 0; para < PARA_VIEWS; ++para) {
        const u8 read = para_read_bit[para], write = para_write_bit[para];
        if (!(((1u << view) & (read | write)))) continue;
        if (para && view == 2 && para != supervisor) continue;
        const bool zero = zero_active();
        if (zero && para != g_geometry.zero_para) continue;
        u8 *const base = g_context_set.window_pool + X86::host_mmu_para_view_offset(g_geometry.window_span, para);
        for (u32 n = 0; n < count;) {
            const bool rw = g_context_set.mapping_flags[(linear >> 12) + n] & write;
            u32 run = 1;
            while (n + run < count && static_cast<bool>(g_context_set.mapping_flags[(linear >> 12) + n + run] & write) == rw)
                ++run;
            const u64 at = static_cast<u64>(n) << 12;
            const i32 protection = PROT_READ | (rw ? PROT_WRITE : 0);
            if (!zero && map_memory(base + linear + at, static_cast<size_t>(run) << 12, protection,
                                    MAP_FIXED | MAP_SHARED, g_backing.ram_fd, offset + at) == MAP_FAILED) return false;
            bool zero_failed = false;
            if (zero)
                zero_ranges(linear + at, static_cast<u64>(run) << 12, [&](u64 to, u64 bytes) {
                    zero_failed |= map_memory(reinterpret_cast<void *>(to), bytes, protection, MAP_FIXED | MAP_SHARED,
                                              g_backing.ram_fd, offset + at + (to - (linear + at))) == MAP_FAILED;
                });
            if (zero_failed) return false;
            n += run;
        }
    }
    return true;
}
#endif

static void reset_host_dispatch_mappings() {
    if (!g_dispatch.enabled) return;
    for (window_context *context : g_context_set.all) {
        if (!context || !context->dispatch) continue;
        for (const auto &[key, physical_page] : context->dispatch_pages) {
            revoke(context->dispatch +
                       static_cast<u64>(dispatch_key_bank(key)) *
                           HOST_DISPATCH_APERTURE_BYTES +
                       static_cast<u64>(dispatch_key_linear(key)) *
                           HOST_DISPATCH_GUEST_PAGE_BYTES,
                   HOST_DISPATCH_GUEST_PAGE_BYTES);
        }
        context->dispatch_pages.clear();
        clear_dispatch_alias_pages(context);
        revoke(context->dispatch, HOST_DISPATCH_TOTAL_BYTES);
    }
    if (g_dispatch.slow_aperture)
        revoke(g_dispatch.slow_aperture, HOST_DISPATCH_APERTURE_BYTES);
    if (++g_dispatch.generation == 0) {
        g_dispatch.generation = 1;
        std::fill(g_dispatch.page_generation.begin(),
                  g_dispatch.page_generation.end(), 0u);
    }
    std::fill(g_dispatch.linear_binding.begin(), g_dispatch.linear_binding.end(),
              DISPATCH_UNBOUND);
    std::fill(g_dispatch.live_banks.begin(), g_dispatch.live_banks.end(), 0u);
    std::fill(g_dispatch.code_write_quarantine.begin(),
              g_dispatch.code_write_quarantine.end(), 0u);
    g_dispatch.published_slots.clear();
    g_dispatch.parked.clear();
    g_counters.dispatch_hard_resets++;
}

static void invalidate_all_host_dispatch_targets() {
    if (!g_dispatch.enabled) return;
    for (auto &[page_index, slots] : g_dispatch.published_slots) {
        if (page_index >= g_dispatch.page_generation.size() ||
            g_dispatch.page_generation[page_index] != g_dispatch.generation)
            continue;
        const u8 bank = static_cast<u8>(page_index / dispatch_ram_pages());
        if (bank >= HOST_DISPATCH_BACKING_BANKS) continue;
        void *fallback = load_dispatch_fallback(bank);
        if (!fallback) continue;
        auto **page = reinterpret_cast<void **>(
            g_dispatch.physical + static_cast<u64>(page_index) *
                                      HOST_DISPATCH_GUEST_PAGE_BYTES);
        for (const dispatch_publication &slot : slots)
            __atomic_store_n(&page[slot.offset], fallback, __ATOMIC_RELEASE);
    }
    for (window_context *context : g_context_set.all) {
        if (!context || !context->dispatch) continue;
        for (auto &[key, alias] : context->dispatch_alias_pages) {
            const u8 bank = dispatch_key_bank(key);
            void *fallback = load_dispatch_fallback(bank);
            if (!fallback) continue;
            auto **page = reinterpret_cast<void **>(
                context->dispatch + static_cast<u64>(bank) * HOST_DISPATCH_APERTURE_BYTES +
                static_cast<u64>(dispatch_key_linear(key)) *
                    HOST_DISPATCH_GUEST_PAGE_BYTES);
            for (const dispatch_publication &slot : alias.published)
                __atomic_store_n(&page[slot.offset], fallback, __ATOMIC_RELEASE);
            clear_dispatch_alias_publications(alias);
        }
    }
    g_dispatch.published_slots.clear();
    g_dispatch.parked.clear();
    std::fill(g_dispatch.live_banks.begin(), g_dispatch.live_banks.end(), 0u);
    std::fill(g_dispatch.code_write_quarantine.begin(),
              g_dispatch.code_write_quarantine.end(), 0u);
    g_counters.dispatch_global_invalidates++;
}

static bool refresh_dispatch_fallback(u8 bank, void *fallback) {
    if (!g_dispatch.enabled || bank >= HOST_DISPATCH_BANKS || !fallback ||
        !g_dispatch.fallback_page)
        return false;
    if (fallback == load_dispatch_fallback(bank)) return true;
    auto **slots = reinterpret_cast<void **>(g_dispatch.fallback_page
    );
    for (size_t n = 0; n < 4096 / sizeof(void *); n++) slots[n] = fallback;
    for (u8 n = 0; n < HOST_DISPATCH_BANKS; n++) store_dispatch_fallback(n, fallback);
    return true;
}

static bool handle_host_dispatch_fault(u8 *address) {
    if (!g_dispatch.enabled) return false;
    const uintptr_t fault = reinterpret_cast<uintptr_t>(address);
    const uintptr_t slow_begin = reinterpret_cast<uintptr_t>(g_dispatch.slow_aperture);
    const bool slow = g_dispatch.slow_aperture &&
        fault >= slow_begin && fault < slow_begin + HOST_DISPATCH_APERTURE_BYTES;
    u8 *const dispatch_base = slow ? g_dispatch.slow_aperture
                                   : g_context_set.current        ? g_context_set.current->dispatch : nullptr;
    const uintptr_t aperture = reinterpret_cast<uintptr_t>(dispatch_base);
    if (!dispatch_base || fault < aperture ||
        fault >= aperture + HOST_DISPATCH_TOTAL_BYTES)
        return false;
    const u8 bank = slow ? HOST_DISPATCH_SLOW_BANK
                         : static_cast<u8>((fault - aperture) / HOST_DISPATCH_APERTURE_BYTES);
    void *fallback = policy_dispatch_fallback(bank);
    if (!refresh_dispatch_fallback(bank, fallback)) return false;
    void *destination = reinterpret_cast<void *>(fault & ~(4096 - 1));
    constexpr u64 fallback_bank_offset = 0;
    void *mapped = map_memory(destination, 4096, PROT_READ,
                        MAP_FIXED | MAP_SHARED, g_backing.ram_fd,
                        static_cast<u64>(g_dispatch.fallback_file_offset +
                                           fallback_bank_offset));
    if (mapped == MAP_FAILED) return false;
    g_counters.dispatch_fault_maps++;
    return true;
}

static void policy_context_published(u32 token, u64 key, u8 *dispatch, u8 *slow) {
    g_backing.machine->context(g_backing.machine->cpu, token, key, dispatch, slow);
}

static void policy_windows_published() {
#if defined(PC_PARA_VIEWS)
    if (zero_active()) {
        zero_flush();
        g_geometry.zero_para = current_para_view();
    }
#endif
    if (g_backing.machine->board_windows)
        g_backing.machine->board_windows(g_backing.machine->board, g_context_set.read_window, g_context_set.write_window, g_context_set.physical_page);
    g_backing.machine->windows(g_backing.machine->cpu, g_context_set.read_window, g_context_set.write_window, g_context_set.physical_page,
                       g_context_set.mapping_flags, g_context_set.pte_address, g_context_set.translation_permissions,
                       WINDOW_VIEWS > 2 ? g_geometry.window_span : 0);
}

static void *policy_dispatch_fallback(u8 bank) {
    return g_backing.machine->fallback(g_backing.machine->cpu, bank);
}

static void policy_lfb_attached(u8 *lfb) {
    if (g_backing.machine->attach_lfb) g_backing.machine->attach_lfb(g_backing.machine->board, lfb);
}

static bool policy_fault(u32 linear, bool write, const u64 *gprs, u64 pc, const u64 *simd_low, u64 *resume_pc,
                         bool outside, const u64 *host_flags, const void *host_fxsave) {
    return g_backing.machine->fault(g_backing.machine->board, linear, write, gprs, pc, simd_low, resume_pc, outside,
                                    host_flags, host_fxsave);
}

static i32 policy_view_for([[maybe_unused]] bool write) {
#if defined(PC_PARA_VIEWS)
    return static_cast<i32>(g_backing.machine->projection(g_backing.machine->cpu, write));
#else
    return -1;
#endif
}

static u8 policy_view_alias([[maybe_unused]] u32 view, [[maybe_unused]] bool write) {
#if defined(PC_PARA_VIEWS)
    return static_cast<u8>((1u << view) | (write ? 1u << g_backing.machine->projection(g_backing.machine->cpu, false) : 0u));
#else
    return 0;
#endif
}

static bool policy_map_views([[maybe_unused]] u32 view, [[maybe_unused]] u32 linear, [[maybe_unused]] u64 offset,
                             [[maybe_unused]] u32 count) {
#if defined(PC_PARA_VIEWS)
    return map_para_views(view, linear, offset, count);
#else
    return true;
#endif
}

static i32 policy_classify_resident([[maybe_unused]] u8 *address, [[maybe_unused]] u32 &linear,
                                    [[maybe_unused]] bool &write, [[maybe_unused]] u64 error,
                                    [[maybe_unused]] bool resident, [[maybe_unused]] u64 pc,
                                    [[maybe_unused]] const u64 *gprs) {
#if defined(PC_PARA_VIEWS)
    if (g_backing.machine && zero_active() && resident) {
        const u64 at = reinterpret_cast<u64>(address);
        const bool guest = at >= 4096 || (g_backing.machine->native && g_backing.machine->native(g_backing.machine->cpu)) ||
                           (g_backing.machine->ci_site && g_backing.machine->ci_site(g_backing.machine->cpu, pc, gprs));
        if (guest && (at < (64ull << 30) || at >= (0xffffull << 48))) {
            if (error == ~0ull) return false;
            write = (error & 2) != 0;
            if (at >= zero_view_bytes || zero_excluded(at >> 12)) {
                if (at < zero_view_bytes) {
                    static bool said{};
                    if (!said)
                        std::fprintf(stderr, "[pc-hostmmu] the guest uses page %08llx, at a host shared page's "
                                     "address: the CI serves its accesses\n", (unsigned long long)(at & ~u64{0xfff}));
                    said = true;
                }
                linear = UINT32_MAX;
                return 3;
            }
            linear = static_cast<u32>(at);
            return 2;
        }
    }
#endif
    return -1;
}

static i32 policy_classify_view([[maybe_unused]] u8 *address, [[maybe_unused]] u32 &linear,
                                [[maybe_unused]] bool &write, [[maybe_unused]] u64 error) {
#if defined(PC_PARA_VIEWS)
    // In a view the error code tells a read from a write (W, bit 1).
    if (const u64 first = X86::host_mmu_para_view_offset(g_geometry.window_span, 0);
        static_cast<u64>(address - g_context_set.window_pool) >= first - X86::host_mmu_para_guard) {
        if (error == ~0ull) return false;
        write = (error & 2) != 0;
        const u64 slot = (1ull << 32) + X86::host_mmu_para_guard;
        const u64 at = static_cast<u64>(address - g_context_set.window_pool) - (first - X86::host_mmu_para_guard);
        if (at % slot < X86::host_mmu_para_guard) {
            linear = UINT32_MAX;
            return 3;
        }
        linear = static_cast<u32>(at % slot - X86::host_mmu_para_guard);
        return 2;
    }
#endif
    return -1;
}

static u64 policy_pool_bytes(u64 window_span) {
#if defined(PC_PARA_VIEWS)
    return X86::host_mmu_pool_bytes(window_span);
#else
    return window_span;
#endif
}

static u64 policy_first_view([[maybe_unused]] u64 window_span) {
#if defined(PC_PARA_VIEWS)
    return X86::host_mmu_para_view_offset(window_span, 0);
#else
    return 0;
#endif
}

static void policy_context_activated(window_context *context) {
    g_context_set.pte_address = context->pte_address;
    g_context_set.translation_permissions = context->translation_permissions;
}

static bool policy_setup_arrays(policy_context &initial) {
    const bool arrays = policy_allocate_arrays(initial);
    g_tables.cached_table_refs = static_cast<u16 *>(calloc(ram_page_count(), sizeof(u16)));
    g_fetch_a.page = static_cast<u8 *>(calloc(ram_page_count(), sizeof(u8)));
    return arrays && g_tables.cached_table_refs && g_fetch_a.page;
}

static void policy_setup_failed(policy_context &initial) {
    free(g_fetch_a.page);
    free(g_tables.cached_table_refs);
    g_fetch_a.page = nullptr;
    g_tables.cached_table_refs = nullptr;
    policy_free_arrays(initial);
}

static void policy_setup_done(policy_context &initial) {
#if defined(PC_PARA_VIEWS)
    g_geometry.zero_view = X86::host_zero_base;
    g_geometry.zero_para = ~0u;
#endif
#if defined(PC_CODE_WRITE_PROFILE)
    g_code_fault_frame_current = {};
    g_code_fault_frames.clear();
    g_code_fault_frame_stamp.assign(ram_page_count(), 0);
    g_code_fault_frame_epoch = 1;
#endif
    g_context_set.pte_address = initial.pte_address;
    g_context_set.translation_permissions = initial.translation_permissions;
    g_fetch_a.dependents.clear();
    g_fetch_a.dependents.resize(ram_page_count());
    g_counters.flushes = g_counters.bails = 0;
    g_counters.page_table_write_faults = g_counters.internal_ad_releases = 0;
    g_counters.fetch_a_watches = g_counters.fetch_a_write_faults = 0;
    g_counters.dispatch_fetch_a_retires = 0;
    g_counters.context_switches = g_counters.context_hits = g_counters.context_misses = 0;
    g_counters.context_directory_invalidations = g_counters.context_table_invalidations = 0;
    g_counters.context_mutation_invalidations = g_counters.context_mutation_pages = 0;
    g_counters.context_suffix_invalidations = 0;
    memset(g_counters.bail_kinds, 0, sizeof g_counters.bail_kinds);
    memset(g_counters.fault_outcomes, 0, sizeof g_counters.fault_outcomes);
    memset(g_counters.code_stores, 0, sizeof g_counters.code_stores);
    memset(g_counters.code_store_undescribed_op, 0, sizeof g_counters.code_store_undescribed_op);
    memset(g_counters.code_store_undescribed_origin, 0, sizeof g_counters.code_store_undescribed_origin);
    g_string_runs = {};
}

static void policy_teardown_begin() {
    print_counters();
#if defined(PC_PARA_VIEWS)
    if (zero_active()) zero_flush();
    g_geometry.zero_view = false;
#endif
#if defined(PC_CODE_WRITE_PROFILE)
    if (!g_code_fault_frames.empty()) {
        fprintf(stderr, "[pc-hostmmu-code-fault-frame] samples=%zu\n",
                g_code_fault_frames.size());
        const auto report = [&](const char *name, auto member) {
            std::vector<u64> sorted;
            sorted.reserve(g_code_fault_frames.size());
            u64 total = 0, maximum = 0, zero = 0;
            size_t max_frame = 0;
            for (size_t n = 0; n < g_code_fault_frames.size(); n++) {
                const u64 value = g_code_fault_frames[n].*member;
                sorted.push_back(value);
                total += value;
                zero += value == 0;
                if (value > maximum) { maximum = value; max_frame = n + 1; }
            }
            std::sort(sorted.begin(), sorted.end());
            const auto pct = [&](u32 p) { return sorted[((sorted.size() - 1) * p) / 100]; };
            fprintf(stderr,
                    "[pc-hostmmu-code-fault-frame] %-12s total=%llu mean=%.3f p50=%llu "
                    "p95=%llu p99=%llu max=%llu@frame%zu zero=%llu\n",
                    name, static_cast<unsigned long long>(total),
                    static_cast<f64>(total) / sorted.size(),
                    static_cast<unsigned long long>(pct(50)),
                    static_cast<unsigned long long>(pct(95)),
                    static_cast<unsigned long long>(pct(99)),
                    static_cast<unsigned long long>(maximum), max_frame,
                    static_cast<unsigned long long>(zero));
        };
        report("faults", &code_fault_frame_sample::faults);
        report("unique-pages", &code_fault_frame_sample::unique_pages);
        report("decoded-span", &code_fault_frame_sample::decoded_span);
        report("offspan", &code_fault_frame_sample::offspan);
    }
#endif
}

static void policy_teardown_end() {
    free(g_tables.cached_table_refs);
    free(g_fetch_a.page);
    g_fetch_a.dependents.clear();
    g_context_set.pte_address = nullptr;
    g_context_set.translation_permissions = nullptr;
    g_tables.cached_table_refs = nullptr;
    g_fetch_a.page = nullptr;
}

#include "contexts.inc"


#include "faults.inc"


#include "lifecycle.inc"

void flush() {
    if (!g_context_set.window_pool) return;
    g_counters.flushes++;
    u64 key{};
    u32 directory[1024]{};
    const bool has_context = g_backing.machine->snapshot(g_backing.machine->cpu, key, directory);
    if (has_context) {
        g_counters.context_switches++;
        const auto retire_written = [](window_context *context) {
            if (!context || !context->page_tables_mutated) return;
            g_counters.context_mutation_invalidations++;
            const u32 before = context->mapped_linear_pages;
            retire_mutated_tables(context);
            g_counters.context_mutation_pages += before - context->mapped_linear_pages;
            context->page_tables_mutated = false;
        };
        retire_written(g_context_set.current);
        window_context *target = nullptr;
        for (window_context *candidate : g_context_set.all) {
            if (candidate->key == key) {
                target = candidate;
                g_counters.context_hits++;
                break;
            }
        }
        if (!target && g_context_set.current->key == ~0ull &&
            !g_context_set.current->mapped_linear_pages) {
            target = g_context_set.current;
            target->key = key;
            g_counters.context_misses++;
        } else if (!target) {
            target = allocate_context(key);
            g_counters.context_misses++;
        }
        if (!target) {
            target = g_context_set.current;
            invalidate_context(target);
            target->key = key;
            target->pde_valid = false;
        }
        retire_written(target);
        bool directory_changed = false;
        const bool directory_identical = target->pde_valid &&
            memcmp(target->pde, directory, sizeof directory) == 0;
        if (target->pde_valid && !directory_identical) {
            for (u32 n = 0; n < 1024; n++) {
                // PS changes the walk; large-page A/D live in this leaf PDE.
                const u32 mapping_bits = 0xFFFFF087u |
                    (((target->pde[n] | directory[n]) & 0x80) ? 0x60u : 0u);
                if ((target->pde[n] & mapping_bits) ==
                    (directory[n] & mapping_bits)) continue;
                directory_changed = true;
                break;
            }
        }
        if (directory_changed) {
            invalidate_context(target);
            g_counters.context_directory_invalidations++;
        }
        if (!directory_identical)
            memcpy(target->pde, directory, sizeof directory);
        target->pde_valid = true;
        activate_context(target);
        target->last_use = ++g_context_set.clock;
        return;
    }
    publish_context_token(nullptr);
    return;
}

void flush_all() {
    if (!g_context_set.window_pool) return;
    sync_current_context();
    for (window_context *context : g_context_set.all) {
        invalidate_context(context);
        context->page_tables_mutated = false;
        context->mutated_tables.clear();
        context->pde_valid = false;
    }
    flush();
}

bool invalidate_page(u32 linear, u32 directory) {
    if (!g_context_set.window_pool || !g_context_set.current) return false;
    const u32 region = linear >> 22, first = region << 10, directory_page = directory >> 12;
    const u64 space = g_context_set.current->key & ~client::permission_view_mask;
    for (window_context *context : g_context_set.all) {
        if (context != g_context_set.current && (context->key & ~client::permission_view_mask) != space)
            continue;
        if (!context->pte_address || !context->translation_permissions) return false;
        if (region_names(context->regions[region], directory_page))
            for (u32 page = first; page < first + 1024; ++page)
                if (context->mapping_flags[page] && (context->translation_permissions[page] & 0x80u) &&
                    (context->pte_address[page] >> 12) == directory_page)
                    return false;
        if (context->unknown_fetch_tables) return false;
        if (region_names(context->fetch_regions[region], directory_page))
            for (const auto &[page, table] : context->dispatch_fetch_table)
                if ((page >> 10) == region && table == directory_page) return false;
    }
    invalidate(linear);
    return true;
}

static void revoke_linear_view(window_context *context, u32 page) {
    if (auto found = g_dispatch.suffix_linear.find(page); found != g_dispatch.suffix_linear.end())
        for (auto *dependency : found->second)
            if (dependency->context == context) dependency->invalidate();
    const u8 flags = context->mapping_flags[page];
    const u64 offset = static_cast<u64>(page) << 12;
    const size_t length = static_cast<size_t>(1) << 12;
    if (g_dispatch.enabled && context && context->dispatch) {
        for (u8 bank = 0; bank < HOST_DISPATCH_BACKING_BANKS; bank++) {
            revoke(context->dispatch +
                       static_cast<u64>(bank) * HOST_DISPATCH_APERTURE_BYTES +
                       static_cast<u64>(page) * HOST_DISPATCH_GUEST_PAGE_BYTES,
                   HOST_DISPATCH_GUEST_PAGE_BYTES);
            const u32 key = dispatch_linear_key(bank, page);
            context->dispatch_pages.erase(key);
            erase_dispatch_alias_page(context, key);
        }
        policy_dispatch_page_dropped(context, page);
    }
    revoke_views(context->pool, offset, length, flags);
    if (flags) g_counters.flush_ranges++;
    context->mapping_flags[page] = 0;
    policy_page_cleared(context, page);
    __atomic_store_n(&context->physical_page[page], 0, __ATOMIC_RELEASE);
}

static void revoke_write_aliases(u32 page);
void revoke_pending_ram(u32 begin, u32 end, const std::vector<u64> &pages, const std::vector<u64> *write_only) {
    if (!g_context_set.window_pool || end <= begin) return;
    const u32 first = begin >> 12, last = std::min<u32>((end - 1) >> 12, ram_page_count() - 1);
    if (first > last) return;
    if (write_only)
        for (u32 w = first >> 6; w <= last >> 6 && w < write_only->size(); ++w) {
            u64 bits = (*write_only)[w];
            if (w == first >> 6) bits &= ~static_cast<u64>(0) << (first & 63);
            if (w == last >> 6 && (last & 63) != 63) bits &= (static_cast<u64>(1) << ((last & 63) + 1)) - 1;
            for (; bits; bits &= bits - 1) {
                const u32 page = w * 64 + static_cast<u32>(__builtin_ctzll(bits));
                if (write_alias_possible(page)) g_counters.pending_write_revokes++;
                revoke_write_aliases(page);
            }
        }
    const auto each_page = [&](auto &&revoke_page) {
        for (u32 w = first >> 6; w <= last >> 6; ++w) {
            u64 bits = pages.empty() ? ~static_cast<u64>(0) : w < pages.size() ? pages[w] : 0;
            if (w == first >> 6) bits &= ~static_cast<u64>(0) << (first & 63);
            if (w == last >> 6 && (last & 63) != 63) bits &= (static_cast<u64>(1) << ((last & 63) + 1)) - 1;
            for (; bits; bits &= bits - 1) revoke_page(w * 64 + static_cast<u32>(__builtin_ctzll(bits)));
        }
    };
    for (window_context *context : g_context_set.all) {
        if (!context->alias_head) continue;
        each_page([&](u32 page) {
            u32 l = context->alias_head[page];
            if (!l) return;
            context->alias_head[page] = 0;
            while (l) {
                const u32 linear = l - 1;
                l = context->alias_next[linear];
                if (context->alias_listed[linear] == page + 1) context->alias_listed[linear] = 0;
                if (__atomic_load_n(&context->physical_page[linear], __ATOMIC_ACQUIRE) == page + 1 &&
                    context->mapping_flags[linear]) {
                    revoke_linear_view(context, linear);
                    g_counters.pending_revokes++;
                }
            }
        });
    }
}

void note_pending_settle() { g_counters.pending_settles++; }

void invalidate(u32 linear) {
    if (!g_context_set.window_pool) return;
    g_counters.invlpgs++;
    const u32 page = linear >> 12;
    const auto invalidate_view = [&](window_context *context) { revoke_linear_view(context, page); };
    if (!g_context_set.current) return;
    const u64 space = g_context_set.current->key & CONTEXT_SPACE_MASK;
    for (window_context *context : g_context_set.all)
        if (context == g_context_set.current || ((context->key & CONTEXT_SPACE_MASK) == space))
            invalidate_view(context);
}

static bool policy_ram_write_fault(u32 page) {
    if (g_fetch_a.page && page < ram_page_count() && g_fetch_a.page[page]) {
        for (const u32 code_physical_page : g_fetch_a.dependents[page])
        {
            host_dispatch_park_fetch_a(code_physical_page, page);
            g_counters.dispatch_fetch_a_retires++;
        }
        g_fetch_a.dependents[page].clear();
    }
    bool handled = invalidate_table_dependents(page);
    if (g_fetch_a.page && page < ram_page_count() && g_fetch_a.page[page]) {
        g_fetch_a.page[page] = 0;
        g_backing.protection.drop(page, detail::ram_protection::fetch_a);
        if (g_backing.machine) {
            g_backing.machine->fetch_table_written(g_backing.machine->cpu);
        }
        if (!g_backing.protection.held(page, detail::ram_protection::table | detail::ram_protection::write_log))
            (void)protect_memory(g_backing.ram + (static_cast<u64>(page) << 12),
                           static_cast<size_t>(1) << 12,
                           PROT_READ | PROT_WRITE);
        g_counters.fetch_a_write_faults++;
        handled = true;
    }
    if (handled) g_counters.page_table_write_faults++;
    return handled;
}

bool page_table_write_fault(u32 physical) {
    const u32 page = physical >> 12;
    const bool logged = write_log_protected_page(page);
    if (logged) write_log_store(page, true);
    const bool handled = policy_ram_write_fault(page);
    return handled || logged;
}

void prepare_internal_write(u32 physical, bool before) {
    const u32 page = physical >> 12;
    if (page >= ram_page_count()) return;
    const bool context_protected =
        g_tables.cached_table_refs && g_tables.cached_table_refs[page];
    const bool fetch_protected = g_fetch_a.page && g_fetch_a.page[page];
    if (!(context_protected || fetch_protected)) return;

    if (before) g_counters.internal_ad_releases++;
    if (before && write_log_protected_page(page)) write_log_store(page, false);
    const i32 protection = before ? (PROT_READ | PROT_WRITE) : PROT_READ;
    if (protect_memory(g_backing.ram + (static_cast<u64>(page) << 12),
                 static_cast<size_t>(1) << 12, protection) == 0) return;
    if (context_protected) (void)invalidate_table_dependents(page);
    if (fetch_protected) {

        for (const u32 code_physical_page : g_fetch_a.dependents[page])
        {
            host_dispatch_invalidate(code_physical_page);
            g_counters.dispatch_fetch_a_retires++;
        }
        g_fetch_a.dependents[page].clear();
        g_fetch_a.page[page] = 0;
        g_backing.protection.drop(page, detail::ram_protection::fetch_a);
        if (g_backing.machine)
            g_backing.machine->fetch_table_written(g_backing.machine->cpu);
    }
}

void reset_profile() {
#if defined(PC_MEMORY_TIMING)
    g_counters.pressure_new_live_maps = 0;
#endif
    g_counters.read_maps = g_counters.write_maps = g_counters.flushes = g_counters.flush_ranges = g_counters.bails = 0;
    g_counters.faults = g_counters.map_calls = g_counters.batched_pages = 0;
    g_counters.invlpgs = 0;
    g_counters.page_table_write_faults = g_counters.internal_ad_releases = 0;
    g_counters.fetch_a_watches = g_counters.fetch_a_write_faults = 0;
    g_counters.context_switches = g_counters.context_hits = g_counters.context_misses = 0;
    g_counters.context_directory_invalidations = g_counters.context_table_invalidations = 0;
    g_counters.context_mutation_invalidations = g_counters.context_mutation_pages = 0;
    g_counters.context_suffix_invalidations = 0;
    g_counters.largest_batch = 0;
    g_counters.mprotect_fallbacks = g_counters.code_revokes = 0;
    memset(g_counters.bail_kinds, 0, sizeof g_counters.bail_kinds);
    g_counters.pending_revokes = g_counters.pending_settles = g_counters.pending_write_revokes = 0;
    memset(g_counters.device_bails, 0, sizeof g_counters.device_bails);
    memset(g_counters.fault_outcomes, 0, sizeof g_counters.fault_outcomes);
    memset(g_counters.code_stores, 0, sizeof g_counters.code_stores);
    memset(g_counters.code_store_undescribed_op, 0, sizeof g_counters.code_store_undescribed_op);
    memset(g_counters.code_store_undescribed_origin, 0, sizeof g_counters.code_store_undescribed_origin);
    g_counters.dispatch_fault_maps = g_counters.dispatch_page_maps = 0;
    g_counters.dispatch_publish_requests = 0;
    g_counters.dispatch_publish_completions = 0;
    g_counters.dispatch_slot_updates = 0;
    g_counters.dispatch_same_target = 0;
    g_counters.dispatch_invalidates = g_counters.dispatch_alias_page_maps = 0;
    g_counters.dispatch_explicit_invalidates = 0;
    g_counters.dispatch_fetch_a_retires = 0;
    std::fill(std::begin(g_counters.dispatch_code_invalidates), std::end(g_counters.dispatch_code_invalidates), 0);
    g_counters.dispatch_global_invalidates = g_counters.dispatch_hard_resets = 0;
    g_counters.dispatch_bank_invalidates = g_counters.dispatch_bank_pages = g_counters.dispatch_bank_slots = 0;
}

#if defined(PC_CODE_WRITE_PROFILE)
void sample_frame() {
    g_code_fault_frames.push_back(g_code_fault_frame_current);
    g_code_fault_frame_current = {};
    if (++g_code_fault_frame_epoch == 0) {
        std::fill(g_code_fault_frame_stamp.begin(), g_code_fault_frame_stamp.end(), 0u);
        g_code_fault_frame_epoch = 1;
    }
}
#endif

bool context_cache_active() {
    return g_context_set.current != nullptr;
}

#if defined(PC_MEMORY_TIMING)
void memory_timing_projection(X86::memory_timing::projection_pressure &s) {
    if (!g_context_set.mapping_flags || !g_context_set.mapped_linear_page) return;
    using clock = std::chrono::steady_clock;
    const auto begin = clock::now();
    s.available = 1; s.context_key = g_context_set.current ? g_context_set.current->key : 0;
    s.listed_pages = g_context_set.mapped_linear_pages;
    for (u32 n = 0; n < g_context_set.mapped_linear_pages; ++n) {
        const auto flags = g_context_set.mapping_flags[g_context_set.mapped_linear_page[n]];
        s.live_pages += (flags & (ALL_VIEWS | write_probe_alias)) != 0;
        s.read_pages += (flags & ALL_VIEWS & ~WRITE_VIEWS) != 0;
        s.write_pages += (flags & WRITE_VIEWS) != 0;
    }
    s.read_maps = g_counters.read_maps; s.write_maps = g_counters.write_maps;
    s.new_live_map_events = g_counters.pressure_new_live_maps;
    s.inspect_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(clock::now() - begin).count();
}
#endif

#include "dispatch.inc"

void protect_code_page(u32 physical_page) {
    policy_code_page_protecting(physical_page);
    if (!g_context_set.window_pool || !g_context_set.mapped_linear_page || !write_alias_possible(physical_page)) return;
    for (window_context *context : g_context_set.all) {
        if (context == g_context_set.current) sync_current_context();
        const bool listed = context->alias_head != nullptr && physical_page < ram_page_count();
        u32 next = listed ? context->alias_head[physical_page] : 0;
        for (u32 n = 0; listed ? next != 0 : n < context->mapped_linear_pages; n++) {
            u32 linear_page;
            if (listed) {
                linear_page = next - 1;
                next = context->alias_next[linear_page];
            } else {
                linear_page = context->mapped_linear_page[n];
            }
            const u32 mapped = __atomic_load_n(&context->physical_page[linear_page],
                                               __ATOMIC_ACQUIRE);
            if (mapped != physical_page + 1 ||
                !(context->mapping_flags[linear_page] & (WRITE_VIEWS | write_probe_alias))) continue;
            revoke_views(context->pool, static_cast<u64>(linear_page) << 12,
                         static_cast<size_t>(1) << 12,
                         context->mapping_flags[linear_page] & (WRITE_VIEWS | write_probe_alias));
            context->mapping_flags[linear_page] &= static_cast<u8>(~(WRITE_VIEWS | write_probe_alias));
            if (!context->mapping_flags[linear_page]) {
                __atomic_store_n(&context->physical_page[linear_page], 0,
                                 __ATOMIC_RELEASE);
                policy_page_cleared(context, linear_page);
            }
            g_counters.code_revokes++;
        }
    }
    write_aliases_revoked(physical_page);
    return;
}

static void revoke_write_aliases(u32 page) {
    if (!write_alias_possible(page)) return;
    for (window_context *context : g_context_set.all) {
        if (context == g_context_set.current) sync_current_context();
        const bool listed = context->alias_head != nullptr;
        u32 next = listed ? context->alias_head[page] : 0;
        for (u32 n = 0; listed ? next != 0 : n < context->mapped_linear_pages; n++) {
            u32 linear_page;
            if (listed) {
                linear_page = next - 1;
                next = context->alias_next[linear_page];
            } else {
                linear_page = context->mapped_linear_page[n];
            }
            if (!(context->mapping_flags[linear_page] & (WRITE_VIEWS | write_probe_alias))) continue;
            const u32 mapped = __atomic_load_n(&context->physical_page[linear_page],
                                               __ATOMIC_ACQUIRE);
            if (mapped != page + 1) continue;
            revoke_views(context->pool, static_cast<u64>(linear_page) << 12,
                             static_cast<size_t>(1) << 12, context->mapping_flags[linear_page] & (WRITE_VIEWS | write_probe_alias));
            context->mapping_flags[linear_page] &= static_cast<u8>(~(WRITE_VIEWS | write_probe_alias));
            if (!context->mapping_flags[linear_page]) {
                __atomic_store_n(&context->physical_page[linear_page], 0,
                                 __ATOMIC_RELEASE);
                policy_page_cleared(context, linear_page);
            }
        }
    }
    write_aliases_revoked(page);
}

bool track_page_table(u32 physical_page) {
    if (!g_context_set.current || !g_tables.cached_table_refs) return false;
    const u32 page = physical_page >> 12;
    if (page >= ram_page_count()) return false;
    if (g_context_set.current->table_page[page]) return true;
    if (!g_tables.cached_table_refs[page] &&
        protect_memory(g_backing.ram + (static_cast<u64>(page) << 12),
                 static_cast<size_t>(1) << 12, PROT_READ) != 0) {
        invalidate_context(g_context_set.current);
        return false;
    }
    g_context_set.current->table_page[page] = 1;
    g_context_set.current->table_list[g_context_set.current->table_pages++] = page;
    g_tables.cached_table_refs[page]++;
    g_backing.protection.hold(page, detail::ram_protection::table);

    revoke_write_aliases(page);
    return true;
}

bool write_log_reprotect(const u64 *bits, size_t pages) {
    if (!g_backing.ram || pages > g_write_log.protected_page.size()) return false;
#if !defined(_WIN32)
    g_write_log.thread = this_thread_id();
#endif
    // Neighbouring pages are protected with one call: each call over a lone page splits RAM's
    // mapping in the kernel.
    u32 run = 0, run_pages = 0;
    const auto protect_run = [&] {
        if (!run_pages) return true;
        if (protect_memory(g_backing.ram + (static_cast<u64>(run) << 12), static_cast<size_t>(run_pages) << 12,
                           PROT_READ) != 0)
            return false;
        for (u32 page = run; page < run + run_pages; ++page) {
            g_write_log.protected_page[page] = 1;
            g_backing.protection.hold(page, detail::ram_protection::write_log);
            revoke_write_aliases(page);
            g_counters.write_log_protections++;
        }
        run_pages = 0;
        return true;
    };
    for (size_t w = 0; w < (pages + 63) / 64; ++w)
        for (u64 left = bits[w]; left; left &= left - 1) {
            const u32 page = static_cast<u32>(w * 64 + static_cast<size_t>(__builtin_ctzll(left)));
            if (page >= pages) break;
            if (!g_write_log.protected_page[page]) {
                if (run_pages && run + run_pages != page && !protect_run()) return false;
                if (!run_pages) run = page;
                run_pages++;
            }
            g_write_log.written[page >> 6] &= ~(u64{1} << (page & 63));
        }
    return protect_run();
}

bool write_log_fetch(u64 *bits, size_t pages) {
    if (!g_backing.ram || pages > g_write_log.protected_page.size()) return false;
    std::copy_n(g_write_log.written.begin(), (pages + 63) / 64, bits);
    return true;
}

bool write_log_protected(u32 physical) { return write_log_protected_page(physical >> 12); }

u8 *host_view() { return g_backing.host_ram; }

bool write_log_take_foreign() {
#if !defined(_WIN32)
    if (!g_write_log.foreign || !g_write_log.foreign_any.exchange(false, std::memory_order_acq_rel)) return false;
    for (size_t w = 0; w < g_write_log.written.size(); ++w)
        for (u64 left = g_write_log.foreign[w].exchange(0, std::memory_order_acq_rel); left; left &= left - 1) {
            const u32 page = static_cast<u32>(w * 64 + static_cast<size_t>(__builtin_ctzll(left)));
            g_write_log.protected_page[page] = 0;
            g_backing.protection.drop(page, detail::ram_protection::write_log);
            g_write_log.written[w] |= u64{1} << (page & 63);
        }
    return true;
#else
    return false;
#endif
}

bool watch_fetch_a_page(u32 structure_physical, u32 code_physical_page) {
    if (!g_backing.ram || !g_fetch_a.page) return false;
    const u32 page = structure_physical >> 12;
    if (page >= ram_page_count()) return false;
    if (g_fetch_a.page[page]) {
        auto &dependents = g_fetch_a.dependents[page];
        if (std::find(dependents.begin(), dependents.end(), code_physical_page) ==
            dependents.end())
            dependents.push_back(code_physical_page);
        host_dispatch_unpark_fetch_a(code_physical_page, page);
        return true;
    }
    const bool already_protected =
        g_tables.cached_table_refs && g_tables.cached_table_refs[page];
    if (!already_protected &&
        protect_memory(g_backing.ram + (static_cast<u64>(page) << 12),
                 static_cast<size_t>(1) << 12, PROT_READ) != 0)
        return false;
    g_fetch_a.page[page] = 1;
    g_backing.protection.hold(page, detail::ram_protection::fetch_a);
    auto &dependents = g_fetch_a.dependents[page];
    dependents.clear();
    dependents.push_back(code_physical_page);
    g_counters.fetch_a_watches++;

    if (write_alias_possible(page)) {
        for (window_context *context : g_context_set.all) {
            for (u32 n = 0; n < context->mapped_linear_pages; n++) {
                const u32 linear_page = context->mapped_linear_page[n];
                if (!(context->mapping_flags[linear_page] & (WRITE_VIEWS | write_probe_alias))) continue;
                const u32 mapped = __atomic_load_n(&context->physical_page[linear_page],
                                                   __ATOMIC_ACQUIRE);
                if (mapped != page + 1) continue;
                revoke_views(context->pool, static_cast<u64>(linear_page) << 12,
                                 static_cast<size_t>(1) << 12, context->mapping_flags[linear_page] & (WRITE_VIEWS | write_probe_alias));
                context->mapping_flags[linear_page] &= static_cast<u8>(~(WRITE_VIEWS | write_probe_alias));
                if (!context->mapping_flags[linear_page]) {
                    __atomic_store_n(&context->physical_page[linear_page], 0,
                                     __ATOMIC_RELEASE);
                    if (context->translation_permissions)
                        context->translation_permissions[linear_page] = 0;
                }
            }
        }
        write_aliases_revoked(page);
    }
    host_dispatch_unpark_fetch_a(code_physical_page, page);
    return true;
}

bool write_alias_requires_fault(u32 physical) {
    if (!g_backing.ram) return false;
    const u32 page = physical >> 12;
    if (page >= ram_page_count()) return false;
    return (g_tables.cached_table_refs && g_tables.cached_table_refs[page]) ||
           (g_fetch_a.page && g_fetch_a.page[page]);
}

static bool policy_write_alias_requires_fault(u32 physical) { return write_alias_requires_fault(physical); }

static void publish_mapped_page(u32 linear_page, u32 mapped_physical_page, u8 alias,
                                u8 replaced = 0) {
    if (g_dispatch.enabled && g_context_set.current && g_context_set.current->dispatch) {
        const u32 old_physical =
            __atomic_load_n(&g_context_set.physical_page[linear_page], __ATOMIC_ACQUIRE);
        if (old_physical && old_physical != mapped_physical_page + 1) {
            for (u8 bank = 0; bank < HOST_DISPATCH_BACKING_BANKS; bank++) {
                revoke(g_context_set.current->dispatch +
                           static_cast<u64>(bank) * HOST_DISPATCH_APERTURE_BYTES +
                           static_cast<u64>(linear_page) * HOST_DISPATCH_GUEST_PAGE_BYTES,
                       HOST_DISPATCH_GUEST_PAGE_BYTES);
                const u32 key = dispatch_linear_key(bank, linear_page);
                g_context_set.current->dispatch_pages.erase(key);
                erase_dispatch_alias_page(g_context_set.current, key);
            }
        }
    }
    if (!g_context_set.listed_page[linear_page]) {
        g_context_set.mapped_linear_page[g_context_set.mapped_linear_pages++] = linear_page;
        g_context_set.listed_page[linear_page] = 1;
    }
    policy_page_mapped(linear_page);
    if (g_context_set.alias_head && mapped_physical_page < ram_page_count() &&
        g_context_set.alias_listed[linear_page] != mapped_physical_page + 1) {
        if (const u32 old = g_context_set.alias_listed[linear_page]) {
            const u32 next = g_context_set.alias_next[linear_page], prev = g_context_set.alias_prev[linear_page];
            if (prev) g_context_set.alias_next[prev - 1] = next;
            else g_context_set.alias_head[old - 1] = next;
            if (next) g_context_set.alias_prev[next - 1] = prev;
        }
        const u32 head = g_context_set.alias_head[mapped_physical_page];
        g_context_set.alias_next[linear_page] = head;
        g_context_set.alias_prev[linear_page] = 0;
        if (head) g_context_set.alias_prev[head - 1] = linear_page + 1;
        g_context_set.alias_head[mapped_physical_page] = linear_page + 1;
        g_context_set.alias_listed[linear_page] = mapped_physical_page + 1;
    }
#if defined(PC_MEMORY_TIMING)
    g_counters.pressure_new_live_maps +=
        !(g_context_set.mapping_flags[linear_page] & (ALL_VIEWS | write_probe_alias));
#endif
    if ((alias & (WRITE_VIEWS | write_probe_alias)) &&
        mapped_physical_page < g_context_set.write_alias_possible.size())
        g_context_set.write_alias_possible[mapped_physical_page] = 1;
    if (alias == write_probe_alias)
        g_context_set.mapping_flags[linear_page] = static_cast<u8>(
            (g_context_set.mapping_flags[linear_page] & ~replaced) | write_probe_alias);
    else if (alias & WRITE_VIEWS)
        g_context_set.mapping_flags[linear_page] = static_cast<u8>(
            (g_context_set.mapping_flags[linear_page] & ~write_probe_alias) | alias);
    else g_context_set.mapping_flags[linear_page] |= alias;
    __atomic_store_n(&g_context_set.physical_page[linear_page], mapped_physical_page + 1,
                     __ATOMIC_RELEASE);
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
    policy_page_published(linear_page, mapped_physical_page, alias);
#endif
}


bool map_pages(u32 linear, u32 physical, u32 count, bool write) {
    if (!g_context_set.window_pool || !g_backing.ram) return false;
    if (!count || count > (1u << 20) || (linear & 0xFFFu) || (physical & 0xFFFu))
        return false;
    const bool lfb = physical >= g_backing.machine->lfb_base &&
                     physical - g_backing.machine->lfb_base < g_backing.lfb_bytes;
    if (lfb) {
        if (static_cast<u64>(physical - g_backing.machine->lfb_base) +
                static_cast<u64>(count) * 4096 > g_backing.lfb_bytes)
            return false;
    } else if (static_cast<u64>(physical) + static_cast<u64>(count) * 4096 >
               g_backing.ram_bytes) {
        return false;
    }
    if (write && !lfb) {
        for (u32 n = 0; n < count; n++)
            if (policy_write_alias_requires_fault(physical + n * 4096)) return false;
    }
    const u64 offset = lfb
        ? g_backing.lfb_file_offset +
              static_cast<u64>(physical - g_backing.machine->lfb_base)
        : static_cast<u64>(physical);
    if (write && !lfb)
        for (u32 n = 0; n < count; n++)
            if (write_log_protected_page((physical >> 12) + n)) write_log_store((physical >> 12) + n, true);
    const i32 view = policy_view_for(write);
    if (view >= 0) {
        g_counters.map_calls++;
    } else {
        const i32 protection = PROT_READ | (write ? PROT_WRITE : 0);
        const auto takes_stores = [&](u32 n) {
            return !write && (g_context_set.mapping_flags[(linear >> 12) + n] & WRITE_VIEWS) != 0;
        };
        for (u32 n = 0; n < count;) {
            const bool keep = takes_stores(n);
            u32 run = 1;
            while (n + run < count && takes_stores(n + run) == keep) ++run;
            const u64 at = static_cast<u64>(n) << 12;
            if (!keep) {
                if (map_memory(g_context_set.window_pool + linear + at, static_cast<size_t>(run) << 12, protection,
                               MAP_FIXED | MAP_SHARED, g_backing.ram_fd, offset + at) == MAP_FAILED) {
                    for (u32 back = 0; back < n; back++)
                        if (!(g_context_set.mapping_flags[(linear >> 12) + back] & ALL_VIEWS))
                            revoke(g_context_set.window_pool + linear + (static_cast<u64>(back) << 12), 4096);
                    return false;
                }
                g_counters.map_calls++;
            }
            n += run;
        }
    }
    const u8 alias = view >= 0 ? policy_view_alias(static_cast<u32>(view), write) : write ? ALL_VIEWS : 1u;
    for (u32 n = 0; n < count; n++) {
        const u32 linear_page = (linear >> 12) + n;
        const u32 mapped_physical_page = (physical >> 12) + n;
        publish_mapped_page(linear_page, mapped_physical_page, alias);
    }
    if (view >= 0 && !policy_map_views(static_cast<u32>(view), linear, offset, count)) std::abort();
    sync_current_context();
    if (write) g_counters.write_maps += count;
    else g_counters.read_maps += count;
    g_counters.batched_pages += count - 1;
    g_counters.largest_batch = std::max(g_counters.largest_batch, count);
    return true;
}

bool map_page(u32 linear, u32 physical, bool write) {
    return map_pages(linear & ~0xFFFu, physical & ~0xFFFu, 1, write);
}

u8 *mapping_flags() { return g_context_set.mapping_flags; }
u32 *pte_addresses() { return g_context_set.pte_address; }
u8 *translation_permissions() { return g_context_set.translation_permissions; }
const u16 *page_table_refs() { return g_tables.cached_table_refs; }
const u8 *fetch_a_pages() { return g_fetch_a.page; }

void note_bail(bail_kind kind) {
    g_counters.bails++;
    g_counters.bail_kinds[static_cast<u8>(kind)]++;
}

void note_device_bail(u32 physical, bool write) {
    note_bail(bail_kind::physical_range);
    g_counters.device_bails[write][physical >> 16]++;
}

void note_fault_outcome(fault_outcome outcome) {
    g_counters.fault_outcomes[static_cast<u8>(outcome)]++;
}

u64 fault_outcome_count(fault_outcome outcome) {
    return g_counters.fault_outcomes[static_cast<u8>(outcome)];
}

string_code_store repeated_string_code_store(u32 page) {
    auto &slot = string_run_slot(page);
    if (slot.page != page + 1) slot = {page + 1, 0, false, 0};
    slot.quiet = 0;
    if (slot.released) return string_code_store::remembered;
    if (++slot.stores < 32) return string_code_store::keep;
    slot.stores = 0;
    slot.released = true;
    return string_code_store::run;
}

void note_code_store(code_store kind, const u8 *host_pc, u32 origin) {
    g_counters.code_stores[static_cast<u8>(kind)]++;
    if (kind != code_store::undescribed || !host_pc) return;
    g_counters.code_store_undescribed_origin[origin & 3]++;
    const u8 *p = host_pc;
    for (u32 n = 0; n < 4 && (*p == 0x66 || *p == 0xf2 || *p == 0xf3 || *p == 0xf0); n++) p++;
    if ((*p & 0xf0) == 0x40) p++;
    const u32 op = *p == 0x0f ? 0x100u + p[1] : *p;
    g_counters.code_store_undescribed_op[op]++;
}

#if defined(PC_CODE_WRITE_PROFILE)
void note_code_page_fault(u32 physical, bool hits_decoded_chunk) {
    g_code_fault_frame_current.faults++;
    if (hits_decoded_chunk) g_code_fault_frame_current.decoded_span++;
    else g_code_fault_frame_current.offspan++;
    const u32 page = physical >> 12;
    if (page < g_code_fault_frame_stamp.size() &&
        g_code_fault_frame_stamp[page] != g_code_fault_frame_epoch) {
        g_code_fault_frame_stamp[page] = g_code_fault_frame_epoch;
        g_code_fault_frame_current.unique_pages++;
    }
}
#endif

void unblock_fault_signals() {
    if (g_backing.backend.map) return;
#if !defined(_WIN32)
    sigset_t signals;
    sigemptyset(&signals);
    sigaddset(&signals, SIGSEGV);
    sigaddset(&signals, SIGBUS);
    sigprocmask(SIG_UNBLOCK, &signals, nullptr);
#endif
}

}

#else

namespace X86::host_mmu {

bool install_mapping_backend(const mapping_backend &) { return false; }
bool prepare_resident_layout(void *(*)(size_t)) { return false; }
void remove_mapping_backend() {}
bool handle_resident_fault(u64, const u64 *, u64, const u64 *, u64 *, const u64 *, const void *, u64) { return false; }
bool setup(const client &, const u8 *, u32, u8 **, u8 **, u8 **, u32 **) { return false; }
void teardown() {}
void flush() {}
void flush_all() {}
void invalidate(u32) {}
bool invalidate_page(u32, u32) { return false; }
void prepare_internal_write(u32, bool) {}
bool page_table_write_fault(u32) { return false; }
bool write_log_reprotect(const u64 *, size_t) { return false; }
bool write_log_fetch(u64 *, size_t) { return false; }
bool write_log_protected(u32) { return false; }
u8 *host_view() { return nullptr; }
bool write_log_take_foreign() { return false; }
void reset_profile() {}
#if defined(PC_CODE_WRITE_PROFILE)
void sample_frame() {}
#endif
#if defined(PC_MEMORY_TIMING)
void memory_timing_projection(X86::memory_timing::projection_pressure &) {}
#endif
bool context_cache_active() { return false; }
bool write_alias_requires_fault(u32) { return false; }
bool map_page(u32, u32, bool) { return false; }
bool map_pages(u32, u32, u32, bool) { return false; }
u8 *mapping_flags() { return nullptr; }
u32 *pte_addresses() { return nullptr; }
u8 *translation_permissions() { return nullptr; }
const u16 *page_table_refs() { return nullptr; }
const u8 *fetch_a_pages() { return nullptr; }
bool track_page_table(u32) { return false; }
bool watch_fetch_a_page(u32, u32) { return false; }
void protect_code_page(u32) {}
void *host_dispatch_publish(u8, u32, u32, void *, void *, void *, u32, u32 *, u8 *, u32,
                            X86::host_dispatch_validation_chain *) {
    return nullptr;
}

void host_dispatch_invalidate(u32) {}
void host_dispatch_code_write(u32, u32, u32, u8) {}
bool host_dispatch_invalidate_bank(u8) { return false; }
void host_dispatch_invalidate_all() {}
void host_dispatch_reset() {}
void note_bail(bail_kind) {}
void note_device_bail(u32, bool) {}
void note_pending_settle() {}
void revoke_pending_ram(u32, u32, const std::vector<u64> &, const std::vector<u64> *) {}
void note_fault_outcome(fault_outcome) {}
u64 fault_outcome_count(fault_outcome) { return 0; }
string_code_store repeated_string_code_store(u32) { return string_code_store::keep; }
void note_code_store(code_store, const u8 *, u32) {}
#if defined(PC_CODE_WRITE_PROFILE)
void note_code_page_fault(u32, bool) {}
#endif
void unblock_fault_signals() {}

}

#endif
