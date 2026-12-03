#include "dc_el1.h"
#include "dc_el1_mmu.h"
#include "el1_host.h"
#include "el1_code_memory.h"
#include "el1_heap_memory.h"
#include "el1_identity_memory.h"
#include "resident_verbs.h"
#include "x86_resident.h"
#include "helpers/mir_code_allocator.h"
#include "helpers/work_pool.h"

#if defined(__APPLE__) && defined(__aarch64__)
#include "system/dreamcast/fastmem/dc_fastmem.h"
#include "system/dreamcast/dc_bus.h"
#include <cstdio>
#include <cstdlib>
#include <span>
#include <vector>
#include <sys/mman.h>
#include <dlfcn.h>
#include <cstring>

namespace el1 {
namespace {
// The resident mapping backend's state: the backings (RAM's file) and an alias pool the
// Dreamcast never asks for.
struct mappings_state {
    std::vector<x86_resident::file_span> files;
    bool add_file(const x86_resident::file_span &f) {
        files.push_back(f);
        return true;
    }
    std::span<const x86_resident::file_span> file_list() const { return files; }
    uint8_t *alias_pool{};
    std::array<x86_resident::alias_span, x86_resident::alias_capacity> aliases{};
    size_t aliases_used{};
    std::array<uint16_t, x86_resident::alias_capacity> free_slots{};
    size_t free_count{};
};

struct dc_verbs : resident_verbs {
    static constexpr const char *tag = "[el1-dc]";
    static void *reserve(size_t) { return MAP_FAILED; }
};
using mapper = x86_resident::mappings<dc_verbs, mappings_state>;

struct adapter {
    fault_context pending{};
    uint64_t pending_address{};
    uint64_t pending_syndrome{};
    void *window{};
    void *mmu_pool{};
    dc_flat_mmu mmu{};
    const uint8_t *ram{};
    int ram_fd{-1};
    mappings_state mappings;
    host_memory::mapping_backend backend{};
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

// The MMU pool's pages, through the mapping backend by RAM file offset.
bool map_pool(void *opaque, uint64_t address, const void *backing, size_t bytes, bool writable) {
    auto &adapter_state = *static_cast<adapter *>(opaque);
    const auto &backend = adapter_state.backend;
    const auto offset = static_cast<uint64_t>(static_cast<const uint8_t *>(backing) - adapter_state.ram);
    return backend.map(backend.opaque, reinterpret_cast<void *>(address), bytes,
                       PROT_READ | (writable ? PROT_WRITE : 0), MAP_FIXED | MAP_SHARED, adapter_state.ram_fd,
                       offset) != MAP_FAILED;
}

bool unmap_pool(void *opaque, uint64_t address, size_t bytes) {
    const auto &backend = static_cast<adapter *>(opaque)->backend;
    return backend.unmap(backend.opaque, reinterpret_cast<void *>(address), bytes) == 0;
}

[[noreturn]] void fault_continuation(adapter *adapter_state) {
    fault_context saved = adapter_state->pending;
    const uint64_t address = adapter_state->pending_address;
    // A data abort's syndrome: WnR (bit 6), a write.
    const auto access = (adapter_state->pending_syndrome >> 6) & 1 ? host_memory::fault_access::write
                                                                    : host_memory::fault_access::read;
    if (dc_fastmem::window_fault(dc_fastmem::resident_entry(), address, access, saved) ==
        host_memory::fault_result::not_ours) {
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

bool fault(void *opaque, uint64_t address, uint64_t syndrome, fault_context &context) {
    auto &adapter_state = *static_cast<adapter *>(opaque);
    adapter_state.pending = context;
    adapter_state.pending_address = address;
    adapter_state.pending_syndrome = syndrome;
    resume_in_c(context, &adapter_state, &fault_continuation);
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
    if (!ram || dc_fastmem::el1_ram_fd() < 0) {
        std::fprintf(stderr, "[el1-dc] no RAM backing; hardware fastmem not up\n");
        return false;
    }
    state.mappings = mappings_state{};
    state.backend = {&state.mappings, &mapper::backing, &mapper::window, &mapper::map, &mapper::protect,
                     &mapper::unmap, nullptr};
    // Registers RAM's file with the VM; the window's aliases and the pool's pages map through it.
    if (!dc_fastmem::install_mapping_backend(state.backend)) {
        std::fprintf(stderr, "[el1-dc] cannot install the mapping backend over RAM %p\n", static_cast<void *>(ram));
        return false;
    }
    state.ram = ram;
    state.ram_fd = dc_fastmem::el1_ram_fd();
    state.dc = &dc;
    state.mmu.initialize(reinterpret_cast<uint64_t>(state.mmu_pool), ram, &state, &map_pool, &unmap_pool,
                         &validate_leaf);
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
