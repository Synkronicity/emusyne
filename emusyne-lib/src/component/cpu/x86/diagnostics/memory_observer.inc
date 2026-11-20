#if defined(PC_MEMORY_TIMING)
template<variants V>
void core<V>::configure_memory_timing(const char *path, std::string_view intervals) {
    if (!path || !*path) { memory_observer.reset(); return; }
    if (native_state) {
        fprintf(stderr, "[memory-timing] select CI before enabling the observer\n");
        std::abort();
    }
    memory_observer = std::make_unique<memory_timing::observer>(path, intervals);
}

template<variants V>
bool core<V>::describe_memory_timing(memory_timing::demand &a) const {
    using memory_timing::memory_type;
    auto passive = [&](u32 address, u32 &value) {
        const u8 *p = ram_at(address, 4);
        if (!p) return false;
        value = u32(p[0]) | (u32(p[1]) << 8) | (u32(p[2]) << 16) | (u32(p[3]) << 24);
        return true;
    };
    a.paging = traits::isa386 && (regs.CR0 & 0x80000000u);
    a.physical = a.linear;
    if (a.paging) {
        if (regs.CR4 & 0x20u) return false;
        a.pde_address = (regs.CR3 & 0xfffff000u) + ((a.linear >> 22) * 4);
        u32 pde{}, pte{};
        if (!passive(a.pde_address, pde) || !(pde & 1) || ((regs.CR4 & 0x10) && (pde & 0x80)))
            return false;
        a.pte_address = (pde & 0xfffff000u) + (((a.linear >> 12) & 1023) * 4);
        if (!passive(a.pte_address, pte) || !(pte & 1)) return false;
        a.physical = (pte & 0xfffff000u) | (a.linear & 4095);
        // The actual access can still use an existing translation after a PTE edit without INVLPG.
        if (host_mmu_physical_page && host_mmu_mapping_flags &&
            (host_mmu_mapping_flags[a.linear >> 12] & (a.kind == memory_timing::access_kind::store ? 2 : 1)) &&
            host_mmu_physical_page[a.linear >> 12])
            a.physical = host_mmu_mapped_physical(a.linear);
        else if (tlb && tlb[(a.linear >> 12) & 2047].tag == (a.linear >> 12) + 1)
            a.physical = tlb[(a.linear >> 12) & 2047].physical_page | (a.linear & 4095);
        a.global = (regs.CR4 & 0x80) && (pte & 0x100);
        a.pde_type = regs.CR3 & 0x10 ? memory_type::uncacheable : memory_type::write_back;
        a.pte_type = pde & 0x10 ? memory_type::uncacheable : memory_type::write_back;
        if (pte & 0x10) a.type = memory_type::uncacheable;
    }
    const bool non_ram = ram_at(a.physical, a.size) == nullptr;
    // BIOS/option-ROM instruction fetches are valid uncached instruction
    // traffic, not MMIO data reads.
    a.mmio = non_ram && a.kind != memory_timing::access_kind::fetch;
    if (non_ram || (regs.CR0 & 0x40000000u)) a.type = memory_type::uncacheable;
    return true;
}

template<variants V>
typename core<V>::memory_timing_ticket core<V>::begin_memory_timing(u32 linear, u32 size, bool write, bool raw_span) {
    memory_timing_ticket t;
    if (!memory_observer || !memory_observer->active || !size) return t;
    if (size > 4096) { ++memory_observer->unsupported; return t; }
    if (!raw_span && (linear & 4095) + size > 4096) return t;
    auto &o = *memory_observer;
    t.generation = o.generation;
    t.nested = o.depth++ != 0;
    if (!t.nested) {
        t.access.kind = write ? memory_timing::access_kind::store : memory_timing::access_kind::load;
        t.access.linear = linear; t.access.size = std::min(size, 4096 - (linear & 4095));
        t.parts = 1;
        t.described = describe_memory_timing(t.access) ? 1 : 0;
        if (t.access.size != size) {
            t.second.kind = t.access.kind;
            t.second.linear = linear + t.access.size;
            t.second.size = size - t.access.size;
            t.parts = 2;
            if (describe_memory_timing(t.second)) t.described |= 2;
        }
    }
    return t;
}

template<variants V>
void core<V>::end_memory_timing(const memory_timing_ticket &t) {
    if (!memory_observer || !t.generation || t.generation != memory_observer->generation) return;
    auto &o = *memory_observer;
    assert(o.depth);
    --o.depth;
    if (t.raw) ++o.raw_accesses;
    if (!t.nested) {
        if (t.described & 1) o.access(t.access); else ++o.unsupported;
        if (t.parts == 2) {
            if (t.described & 2) o.access(t.second); else ++o.unsupported;
        }
    }
}

template<variants V>
typename core<V>::memory_timing_ticket core<V>::begin_memory_timing_raw(
    const void *address, u32 size, bool write) {
    if (!memory_observer || !memory_observer->active) return {};
    const uintptr_t at = reinterpret_cast<uintptr_t>(address);
    constexpr u64 span = u64(1) << 32;
    for (const u8 *window : std::array<const u8 *, 2>{host_mmu_window, host_mmu_write_window}) {
        const auto base = reinterpret_cast<uintptr_t>(window);
        if (at < base || at - base >= span) continue;
        const auto delta = at - base;
        const u32 linear = u32(delta);
        auto t = begin_memory_timing(linear, size, write, true);
        t.raw = true;
        return t;
    }
    ++memory_observer->unsupported;
    return {};
}

template<variants V>
void core<V>::memory_timing_fetch(u32 linear, u32 size) {
    if (!memory_observer || !memory_observer->active) return;
    auto &o = *memory_observer;
    o.depth = 0; ++o.generation;
    if (o.fetch_unretired && o.fetch_pc == linear) return;
    o.fetch_pc = linear; o.fetch_unretired = true; ++o.instructions;
    while (size) {
        memory_timing::demand a;
        a.kind = memory_timing::access_kind::fetch;
        a.linear = linear; a.size = std::min(size, 4096 - (linear & 4095));
        if (describe_memory_timing(a)) o.access(a); else ++o.unsupported;
        size -= a.size; linear += a.size;
    }
}

template<variants V>
void core<V>::memory_timing_ad(u32 physical, u8 value) {
    if (!memory_observer || !memory_observer->active) return;
    auto &o = *memory_observer;
    const u8 *p = ram_at(physical, 4);
    if (!p || (physical & 3)) { ++o.unsupported; return; }
    const u32 before = u32(p[0]) | (u32(p[1]) << 8) | (u32(p[2]) << 16) | (u32(p[3]) << 24);
    const u32 after = (before & ~255u) | value;
    if (before == after) return;
    if (!o.depth) ++o.ad_outside_execution;
    for (auto &m : o.models) m.ad_update(physical, before, after, memory_timing::memory_type::write_back);
}

template<variants V>
void core<V>::memory_timing_frame(u64 frame, u64 cycles) {
    memory_timing_pressure(false, frame);
    if (memory_observer) memory_observer->frame(frame, cycles);
}

template<variants V>
void core<V>::memory_timing_pressure(bool after_cr3, u64 frame) {
    if (!memory_observer || !memory_observer->active) return;
    const auto tables = memory_timing::scan_page_tables(regs.CR0, regs.CR3, regs.CR4,
        [&](u32 physical, u32 size) { return ram_at(physical, size); });
    memory_timing::projection_pressure host;
    if (memory_timing_projection) memory_timing_projection(host);
    memory_observer->pressure(tables, host, after_cr3, frame);
}
#endif
