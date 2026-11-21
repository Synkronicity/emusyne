#include "dc_el1.h"
#include "dc_el1_mmu.h"
#include "el1_host.h"
#include "el1_code_memory.h"
#include "el1_heap_memory.h"
#include "el1_identity_memory.h"
#include "helpers/mir_code_allocator.h"
#include "helpers/work_pool.h"

#if defined(__APPLE__) && defined(__aarch64__)
#include "system/dreamcast/fastmem/dc_fastmem.h"
#include "system/dreamcast/dc_bus.h"
#include <cstdio>
#include <cstdlib>
#include <sys/mman.h>
#include <dlfcn.h>
#include <cstring>

namespace el1 {
namespace {
struct adapter {
    fault_context pending{};
    uint64_t pending_address{};
    void *window{};
    void *mmu_pool{};
    dc_flat_mmu mmu{};
    const uint8_t *ram{};
    DREAMCAST::core *dc{};
} state;

constexpr uint64_t el1_mmu_slots = dc_flat_mmu::slot_count;
constexpr uint64_t el1_mmu_slot_bytes = dc_flat_mmu::slot_bytes;

void require_mapping(bool ok) {
    if (!ok) {
        std::fprintf(stderr, "[el1-dc] stage-1 mapping operation failed; refusing a stale/retrying access\n");
        std::abort();
    }
}

void *mmu_asid(void *opaque, uint32_t asid) {
    auto &adapter_state = *static_cast<adapter *>(opaque);
    require_mapping(adapter_state.mmu.select(asid));
    return reinterpret_cast<void *>(adapter_state.mmu.base());
}

bool mmu_map(void *opaque, uint32_t va, uint32_t pa, uint8_t pr, uint32_t pgbytes) {
    auto &adapter_state = *static_cast<adapter *>(opaque);
    return adapter_state.mmu.map(va, pa, pr, pgbytes);
}

void mmu_unmap(void *opaque, uint32_t va, uint32_t pgbytes) {
    auto &adapter_state = *static_cast<adapter *>(opaque);
    require_mapping(adapter_state.mmu.unmap(va, pgbytes));
}

void mmu_flush(void *opaque) {
    auto &adapter_state = *static_cast<adapter *>(opaque);
    const bool retain = adapter_state.dc && (adapter_state.dc->host_memory.ti_lazy_mode == 1 ||
        (adapter_state.dc->host_memory.ti_lazy_mode == 2 && adapter_state.dc->host_memory.disc_wince_approved));
    require_mapping(adapter_state.mmu.invalidate(retain));
}

bool validate_leaf(void *opaque, uint32_t va, uint32_t pa, bool writable, uint32_t &cookie) {
    auto &adapter_state = *static_cast<adapter *>(opaque);
    if (!adapter_state.dc) return false;
    // Only P1/P2 are architecturally untranslated.
    if (va >= 0x80000000u && va < 0xc0000000u) {
        const uint32_t phys = va & 0x1fffffffu;
        if (phys < 0x0c000000u || phys >= 0x0e000000u || (phys & 0xffffffu) != pa) return false;
        cookie = 0x80000000u;
        return true;
    }
    if (va >= 0x80000000u) return false;
    // The CE walk indexes its PTE by VA[15:12], not by 1KB granule.
    uint32_t granule = 0, ptel = 0;
    if (!adapter_state.dc->cpu.wince_walk_pa(va, granule, &ptel)) return false;
    if ((granule << 10) < 0x0c000000u || (granule << 10) >= 0x0e000000u ||
        ((granule << 10) & 0xffffffu) != pa) return false;
    const uint32_t attributes = ptel & 0x3ffu;
    if (!(attributes & 0x90u)) return false; // 1KB
    if (writable && (!(attributes & 0x4u) || !(attributes & 0x20u))) return false; // D and PR.W
    cookie = attributes;
    return true;
}

bool common_ready = false;
bool ensure_common() {
    if (common_ready) return true;
    if (!identity_memory::capture_startup() || !heap_memory::initialize() || !code_memory::initialize()) return false;
    common_ready = true;
    return true;
}

bool map_alias(void *opaque, uint64_t window_offset, uint64_t backing_offset, uint64_t bytes, bool writable) {
    auto &adapter_state = *static_cast<adapter *>(opaque);
    return map_resident_memory(reinterpret_cast<uint64_t>(adapter_state.window) + window_offset,
                               adapter_state.ram + backing_offset, bytes, writable);
}

[[noreturn]] void fault_continuation(adapter *adapter_state) {
    fault_context saved = adapter_state->pending;
    const uint64_t address = adapter_state->pending_address;
    if (!dc_fastmem::handle_el1_fault(address, saved.gpr.data(), &saved.pc,
                                      saved.simd_low.data(), saved.simd_high.data())) {
        Dl_info symbol_info{};
        dladdr(reinterpret_cast<void *>(saved.pc), &symbol_info);
        std::fprintf(stderr, "[el1-dc] unowned fault address=%llx pc=%llx (%s+%#llx in %s)\n",
                     static_cast<unsigned long long>(address),
                     static_cast<unsigned long long>(saved.pc),
                     symbol_info.dli_sname ? symbol_info.dli_sname : "?",
                     static_cast<unsigned long long>(saved.pc - reinterpret_cast<uint64_t>(symbol_info.dli_saddr)),
                     symbol_info.dli_fname && std::strrchr(symbol_info.dli_fname, '/') ? std::strrchr(symbol_info.dli_fname, '/') + 1 : "?");
        std::abort();
    }
    el1_resume_fault_context(&saved);
}

bool fault(void *opaque, uint64_t address, uint64_t, fault_context &context) {
    auto &adapter_state = *static_cast<adapter *>(opaque);
    adapter_state.pending = context;
    adapter_state.pending_address = address;
    context.gpr[0] = reinterpret_cast<uint64_t>(&adapter_state);
    context.pc = reinterpret_cast<uint64_t>(&fault_continuation);
    // the interrupted leaf's red zone
    context.sp -= 128;
    return true;
}
} // namespace

bool prepare_dc_memory() {
    if (!ensure_common()) return false;
    jsm::mir_code::select_sh4_allocator(code_memory::allocator());
    if (!state.window) {
        void *window = ::mmap(nullptr, dc_fastmem::EL1_FASTMEM_SIZE, PROT_NONE, MAP_ANON | MAP_PRIVATE, -1, 0);
        if (window == MAP_FAILED) {
            std::perror("[el1-dc] reserve guest window");
            return false;
        }
        if (!add_resident_memory_window(window, dc_fastmem::EL1_FASTMEM_SIZE)) {
            std::fprintf(stderr, "[el1-dc] cannot register guest window %p\n", window);
            ::munmap(window, dc_fastmem::EL1_FASTMEM_SIZE);
            return false;
        }
        state.window = window;
        dc_fastmem::set_el1_window(window);
        std::fprintf(stderr, "[el1-dc] guest window %p + %llu bytes\n", window,
                     static_cast<unsigned long long>(dc_fastmem::EL1_FASTMEM_SIZE));
    }
    if (!state.mmu_pool) {
        const size_t pool_bytes = el1_mmu_slots * el1_mmu_slot_bytes;
        void *pool = ::mmap(nullptr, pool_bytes, PROT_NONE, MAP_ANON | MAP_PRIVATE, -1, 0);
        if (pool == MAP_FAILED) {
            std::perror("[el1-dc] reserve MMU window pool");
            return false;
        }
        if (!add_resident_memory_window(pool, pool_bytes)) {
            std::fprintf(stderr, "[el1-dc] cannot register MMU window pool %p\n", pool);
            ::munmap(pool, pool_bytes);
            return false;
        }
        state.mmu_pool = pool;
        std::fprintf(stderr, "[el1-dc] MMU window pool %p (%llu slots x %llu GB)\n", pool,
                     static_cast<unsigned long long>(el1_mmu_slots),
                     static_cast<unsigned long long>(el1_mmu_slot_bytes >> 30));
    }
    return true;
}

bool install_dc_memory(DREAMCAST::core &dc) {
    if (!state.window) return false;
    dc.cpu.async_jit.drain();
    g_work_pool.start_default();
    if (!g_work_pool.prepare_workers(&heap_memory::register_current_allocations)) return false;
    g_work_pool.seal_size();
    if (dc.cpu.jit_enable) dc.cpu.ensure_jit();
    if (!dc_fastmem::el1_ram_base()) {
        const bool fastmem = dc.cpu.hw_fastmem;
        dc.option_changed("sh4_hw_fastmem", 1);
        if (!dc_fastmem::el1_ram_base()) return false;
        dc.cpu.hw_fastmem = fastmem;
    }
    const auto &disc = dc.gdrom.disc.data;
    if (disc.ptr && disc.sz && !identity_memory::add(disc.ptr, disc.sz)) return false;
    auto *ram = static_cast<uint8_t *>(dc_fastmem::el1_ram_base());
    if (!ram) {
        std::fprintf(stderr, "[el1-dc] no RAM backing; hardware fastmem not up\n");
        return false;
    }
    if (!add_resident_memory_backing(ram, dc_fastmem::EL1_RAM_SIZE)) {
        std::fprintf(stderr, "[el1-dc] cannot register RAM backing %p\n", static_cast<void *>(ram));
        return false;
    }
    state.ram = ram;
    state.dc = &dc;
    state.mmu.initialize(reinterpret_cast<uint64_t>(state.mmu_pool), ram, &state,
        [](void *, uint64_t address, const void *backing, size_t bytes, bool writable) {
            return map_resident_memory(address, backing, bytes, writable);
        }, [](void *, uint64_t address, size_t bytes) {
            return unmap_resident_memory(address, bytes);
        }, &validate_leaf);
    dc_fastmem::set_el1_mapper(&state, &map_alias);
    dc_fastmem::set_el1_mmu_backend(&state, &mmu_asid, &mmu_map, &mmu_unmap, &mmu_flush);
    const resident_memory_backend memory{&state, &fault};
    if (!set_resident_memory_backend(&memory)) return false;
    std::fprintf(stderr, "[el1-dc] resident backend installed (RAM %p, %llu MiB, lazy aliases)\n",
                 static_cast<void *>(ram),
                 static_cast<unsigned long long>(dc_fastmem::EL1_RAM_SIZE >> 20));
    return true;
}

void remove_dc_memory() {
    if (state.dc) state.dc->cpu.async_jit.drain();
    const auto &mmu_stats = state.mmu.stats;
    std::fprintf(stderr, "[el1-dc-mmu] maps=%llu full-flush=%llu selective-flush=%llu checked=%llu kept=%llu revoked=%llu dormant-evict=%llu asid-evict=%llu\n",
        static_cast<unsigned long long>(mmu_stats.maps), static_cast<unsigned long long>(mmu_stats.full_flushes),
        static_cast<unsigned long long>(mmu_stats.selective_flushes), static_cast<unsigned long long>(mmu_stats.checked),
        static_cast<unsigned long long>(mmu_stats.kept), static_cast<unsigned long long>(mmu_stats.revoked),
        static_cast<unsigned long long>(mmu_stats.dormant_evictions), static_cast<unsigned long long>(mmu_stats.asid_evictions));
    const auto stats = get_resident_memory_stats();
    std::fprintf(stderr, "[el1-dc] resident faults=%llu mapped-pages=%llu tables=%llu\n",
                 static_cast<unsigned long long>(stats.faults),
                 static_cast<unsigned long long>(stats.mappings),
                 static_cast<unsigned long long>(stats.table_bytes));
    if (restartable()) {
        state.dc = nullptr;
        state.ram = nullptr;
    }
}
} // namespace el1
#else
namespace el1 {
bool prepare_dc_memory() { return false; }
bool install_dc_memory(DREAMCAST::core &) { return false; }
void remove_dc_memory() {}
}
#endif
