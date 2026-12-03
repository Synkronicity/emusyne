// The Xbox 360 at EL1 (2026-12-01). The machine's CPU thread runs inside the vCPU. The PowerPC
// binding of the host memory layer (component/cpu/ppc/host_mmu) keeps its windows and dispatch
// aperture here: prepare gives it a window reserver bounded by stage 1's address bits, install gives
// it the mapping verbs (x86_resident's, over this host's), and a fault in a window goes to it. A
// fault nobody owns stops with where it happened.
#include "x360_el1.h"
#include "el1_host.h"
#include "el1_code_memory.h"
#include "el1_heap_memory.h"
#include "el1_identity_memory.h"
#include "pc_window_reservation.h"
#include "x86_resident.h"

#if defined(__APPLE__) && defined(__aarch64__)
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <map>
#include <span>
#include <vector>
#include <sys/mman.h>
#include <mach/mach.h>
#include <unistd.h>
#include <mach/mach_vm.h>
#include "component/cpu/ppc/host_mmu/ppc_host_mmu.h"

namespace el1 {
namespace {
struct adapter {
    fault_context pending{};
    uint64_t pending_address{};
    uint64_t pending_syndrome{};
    jsm_system *machine{};
} state;

// The layer's mapping verbs: x86_resident's generic ones over this host's, except the aperture's
// private slot pages. Those are 8 KB here (a slot per 4-byte instruction), where x86_resident's
// alias pool holds 32 KB ones, so this adapter keeps a pool of its own for them.
using el1::x86_resident::file_span;
using el1::x86_resident::alias_span;
constexpr size_t slot_page_bytes = 8192;
constexpr size_t slot_page_capacity = 4096;
struct mapping_state {
    std::vector<file_span> files;
    bool add_file(const file_span &f) {
        files.push_back(f);
        return true;
    }
    std::span<const file_span> file_list() const { return files; }
    // x86_resident's own 32 KB alias pool: never used by this binding, so it is empty.
    uint8_t *alias_pool{};
    std::array<alias_span, x86_resident::alias_capacity> aliases{};
    size_t aliases_used{};
    std::array<uint16_t, x86_resident::alias_capacity> free_slots{};
    size_t free_count{};
    // The 8 KB slot pages: address -> slot.
    uint8_t *slot_pool{};
    std::map<uint64_t, uint16_t> slot_pages;
    std::vector<uint16_t> free_slot_pages;
} mapping;

void *reserve_window(size_t bytes) {
    // As hvf/pc_el1.cpp reserves: inside stage 1's addresses, above the system's 64-448 GB region,
    // never over anything (Mach FIXED without OVERWRITE).
    const unsigned va_bits = stage1_va_bits();
    if (!va_bits) return MAP_FAILED;
    const uint64_t ceiling = 1ull << va_bits;
    constexpr uint64_t floor = 16ull << 30;
    static uint64_t cursor = floor;
    uint64_t chosen{};
    kern_return_t map_error = KERN_SUCCESS;
    const auto query_region = [](uint64_t address) -> window_reservation::region {
        mach_vm_address_t next = address;
        mach_vm_size_t size{};
        uint32_t depth = 0;
        vm_region_submap_short_info_data_64_t info{};
        mach_msg_type_number_t count = VM_REGION_SUBMAP_SHORT_INFO_COUNT_64;
        kern_return_t query;
        do {
            next = address;
            count = VM_REGION_SUBMAP_SHORT_INFO_COUNT_64;
            query = mach_vm_region_recurse(mach_task_self(), &next, &size, &depth,
                reinterpret_cast<vm_region_recurse_info_t>(&info), &count);
            if (query == KERN_SUCCESS && info.is_submap) ++depth;
            else break;
        } while (true);
        if (query == KERN_INVALID_ADDRESS) return {window_reservation::query_state::no_more_regions};
        if (query != KERN_SUCCESS) return {window_reservation::query_state::failed};
        return {window_reservation::query_state::occupied, next, size};
    };
    const auto reserve_at = [&](uint64_t candidate, uint64_t length) {
        mach_vm_address_t address = candidate;
        map_error = mach_vm_map(mach_task_self(), &address, length, 0, VM_FLAGS_FIXED,
            MEMORY_OBJECT_NULL, 0, false, VM_PROT_NONE, VM_PROT_READ | VM_PROT_WRITE, VM_INHERIT_NONE);
        return map_error == KERN_SUCCESS;
    };
    const auto result = window_reservation::next_fit(floor, ceiling, static_cast<uint64_t>(::getpagesize()),
                                                     bytes, cursor, chosen, query_region, reserve_at);
    if (result == window_reservation::result::reserved) return reinterpret_cast<void *>(chosen);
    std::fprintf(stderr, "[el1-x360] cannot reserve a %zu-byte window inside %u-bit addresses (%d)\n", bytes,
                 va_bits, static_cast<int>(result));
    return MAP_FAILED;
}

struct hvf_verbs {
    static constexpr const char *tag = "[el1-x360]";
    static bool register_backing(void *address, size_t bytes) { return add_resident_memory_backing(address, bytes); }
    static bool register_window(void *address, size_t bytes) { return add_resident_memory_window(address, bytes); }
    static bool register_reserved(void *address, size_t bytes) {
        return add_resident_memory_window(address, bytes) ||
               unmap_resident_memory(reinterpret_cast<uint64_t>(address), bytes);
    }
    static void *reserve(size_t bytes) { return reserve_window(bytes); }
    static bool map(uint64_t va, const void *host, size_t bytes, bool writable) {
        return map_resident_memory(va, host, bytes, writable);
    }
    static bool protect(uint64_t va, size_t bytes, bool readable, bool writable) {
        return protect_resident_memory(va, bytes, readable, writable);
    }
    static bool unmap(uint64_t va, size_t bytes) { return unmap_resident_memory(va, bytes); }
};
using mapper = x86_resident::mappings<hvf_verbs, mapping_state>;

// The slot pages a range covers go back to the pool.
void release_slot_pages(uint64_t address, size_t bytes) {
    auto it = mapping.slot_pages.lower_bound(address >= slot_page_bytes ? address - slot_page_bytes + 1 : 0);
    while (it != mapping.slot_pages.end() && it->first < address + bytes) {
        if (it->first + slot_page_bytes > address) {
            mapping.free_slot_pages.push_back(it->second);
            it = mapping.slot_pages.erase(it);
        } else ++it;
    }
}

int unmap_verb(void *opaque, void *pointer, size_t bytes) {
    release_slot_pages(reinterpret_cast<uint64_t>(pointer), bytes);
    return mapper::unmap(opaque, pointer, bytes);
}

void *map_verb(void *opaque, void *pointer, size_t bytes, int prot, int flags, int fd, uint64_t offset) {
    const auto address = reinterpret_cast<uint64_t>(pointer);
    if ((flags & MAP_FIXED) && (flags & MAP_ANON) && fd < 0 && prot == (PROT_READ | PROT_WRITE) &&
        bytes == slot_page_bytes) {
        if (unmap_verb(opaque, pointer, bytes) || mapping.free_slot_pages.empty()) return MAP_FAILED;
        const uint16_t slot = mapping.free_slot_pages.back();
        if (!hvf_verbs::map(address, mapping.slot_pool + size_t{slot} * slot_page_bytes, bytes, true))
            return MAP_FAILED;
        mapping.free_slot_pages.pop_back();
        mapping.slot_pages[address] = slot;
        return pointer;
    }
    if (flags & MAP_FIXED) release_slot_pages(address, bytes);
    return mapper::map(opaque, pointer, bytes, prot, flags, fd, offset);
}

bool common_ready = false;
bool ensure_common() {
    if (common_ready) return true;
    if (!identity_memory::capture_startup() || !heap_memory::initialize() || !code_memory::initialize()) return false;
    common_ready = true;
    return true;
}

[[noreturn]] void fault_continuation(adapter *adapter_state) {
    fault_context saved = adapter_state->pending;
    // A fault in the layer's windows or aperture: its direction is the syndrome's WnR.
    if (PPC::host_mmu::active() &&
        PPC::host_mmu::handle_resident_fault(adapter_state->pending_address, saved.gpr.data(), saved.pc, &saved.pc,
                                             ((adapter_state->pending_syndrome >> 6) & 1) << 1))
        el1_resume_fault_context(&saved);
    Dl_info symbol_info{};
    dladdr(reinterpret_cast<void *>(saved.pc), &symbol_info);
    const char *file = symbol_info.dli_fname && std::strrchr(symbol_info.dli_fname, '/')
        ? std::strrchr(symbol_info.dli_fname, '/') + 1 : "?";
    std::fprintf(stderr, "[el1-x360] unowned fault address=%llx syndrome=%llx pc=%llx (%s+%#llx in %s)\n",
                 static_cast<unsigned long long>(adapter_state->pending_address),
                 static_cast<unsigned long long>(adapter_state->pending_syndrome),
                 static_cast<unsigned long long>(saved.pc),
                 symbol_info.dli_sname ? symbol_info.dli_sname : "?",
                 static_cast<unsigned long long>(saved.pc - reinterpret_cast<uint64_t>(symbol_info.dli_saddr)),
                 file);
    std::abort();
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

bool prepare_x360_memory() {
    return ensure_common() && PPC::host_mmu::prepare_resident_layout(&reserve_window);
}

bool install_x360_memory(jsm_system &machine) {
    state.machine = &machine;
    if (PPC::host_mmu::active()) {
        void *pool = ::mmap(nullptr, slot_page_bytes * slot_page_capacity, PROT_READ | PROT_WRITE,
                            MAP_ANON | MAP_PRIVATE, -1, 0);
        if (pool == MAP_FAILED || !add_resident_memory_backing(pool, slot_page_bytes * slot_page_capacity)) {
            std::fprintf(stderr, "[el1-x360] cannot back the aperture's slot pages\n");
            return false;
        }
        mapping.slot_pool = static_cast<uint8_t *>(pool);
        mapping.free_slot_pages.clear();
        for (size_t n = slot_page_capacity; n-- > 0;) mapping.free_slot_pages.push_back(static_cast<uint16_t>(n));
        const host_memory::mapping_backend verbs{&mapping, &mapper::backing, &mapper::window, &map_verb,
                                                 &mapper::protect, &unmap_verb, nullptr};
        if (!PPC::host_mmu::install_mapping_backend(verbs)) {
            std::fprintf(stderr, "[el1-x360] the host memory layer refused the mapping verbs\n");
            return false;
        }
    } else {
        std::fprintf(stderr, "[el1-x360] the host memory layer does not hold RAM: interpreter only\n");
    }
    const resident_memory_backend memory{&state, &fault};
    if (!set_resident_memory_backend(&memory)) return false;
    std::fprintf(stderr, "[el1-x360] resident backend installed\n");
    return true;
}

void remove_x360_memory() {
    if (PPC::host_mmu::active()) {
        PPC::host_mmu::print_counters();
        PPC::host_mmu::remove_mapping_backend();
    }
    const auto stats = get_resident_memory_stats();
    std::fprintf(stderr, "[el1-x360] resident faults=%llu mapped-pages=%llu tables=%llu\n",
                 static_cast<unsigned long long>(stats.faults),
                 static_cast<unsigned long long>(stats.mappings),
                 static_cast<unsigned long long>(stats.table_bytes));
    if (restartable()) state.machine = nullptr;
}
} // namespace el1
#else
namespace el1 {
bool prepare_x360_memory() { return false; }
bool install_x360_memory(jsm_system &) { return false; }
void remove_x360_memory() {}
}
#endif
