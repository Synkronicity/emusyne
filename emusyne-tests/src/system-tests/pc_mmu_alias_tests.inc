// Checked continuations and raw accesses share translation ownership and A/D
// lifetime. This exercises the real process mappings, not a second memory model.
namespace X86 {
template<variants V> struct x86_region_test_access {
    template<class T> static T alias_read(core<V> &cpu, u32 linear) {
        cpu.d.asize32 = true;
        return cpu.template cached_read<T, false, false, false, false, false, true>(SEG_DS, linear);
    }

    template<class T> static void alias_write(core<V> &cpu, u32 linear, T value) {
        cpu.d.asize32 = true;
        cpu.template cached_write<T, false, false, false, false, false, true>(SEG_DS, linear, value);
    }

    static void alias_invalidate(core<V> &cpu, u32 linear) { cpu.invalidate_tlb(linear); }
};
}

namespace {
struct alias_result {
    u32 value{};
    u8 ad{};
    bool live{}, mapped{}, invalidated_a{}, remap_ok{true};
    bool operator==(const alias_result &) const = default;
};

template<class T>
alias_result alias_case(bool checked, bool write, u32 phase, bool clear_dirty) {
    system_config config{};
    config.pc_cpu = static_cast<i32>(PC::cpu_kind::pentium2);
    config.pc_bios = 1; config.pc_ram_mb = 16; config.pc_cpu_mhz = 300;
    PC::core pc(config); pc.reset();
    constexpr u32 pd = 0x1000, pt = 0x2000, pt2 = 0x3000;
    constexpr u32 data = 0x12000, other = 0x13000, collision = data + 0x800000;
    constexpr u32 pte = pt + (data >> 12) * 4;
    const auto put = [&](u32 a, u32 v) { std::memcpy(pc.ram_at(a), &v, 4); };
    put(pd, pt | 0x27); put(pd + 8, pt2 | 0x27);
    put(pte, data | (phase == 4 ? 0x27 : 0x67));
    put(pt2 + ((collision >> 12) & 1023) * 4, other | 0x67);
    put(data, 0x13579bdf); put(other, 0x76543210);
    return pc.cpu.visit([&](auto &cpu) -> alias_result {
        cpu.regs.CR3 = pd; cpu.regs.CR0 = 0x80000001; cpu.regs.CS = 0x1b;
        cpu.clear_access_cpl(); cpu.segd[X86::SEG_CS].pl = 3;
        auto &ds = cpu.segd[X86::SEG_DS];
        ds.base = 0; ds.limit = UINT32_MAX; ds.flat = ds.flat_write = ds.valid = ds.wr = true;
        using Access = X86::x86_region_test_access<std::remove_reference_t<decltype(cpu)>::variant>;
        return cpu.test_host_mmu_chain([&](bool &active, bool &raw) -> alias_result {
            active = raw = true;
            const auto address = [&](u32 a, bool store) {
                auto *base = store ? pc.host_mmu_write_window : pc.host_mmu_window;
                return reinterpret_cast<volatile T *>(base +
                    a);
            };
            const auto collide = [&] { return *address(collision, false); };
            if (phase == 3) (void)collide(); // mapped collider, then target owns its slot
            if (*address(data, false) != T(0x13579bdf)) std::abort();
            if (phase != 4 && phase != 6) *address(data, true) = T(0x13579bdf);
            if (phase == 1) (void)collide();
            if (phase == 6) {
                // Exact late-replay direction: JIT's checked store used to
                // refresh a read alias's cold owner; CI's raw store did not.
                // A later PTE edit would retain only the JIT-side mapping.
                (void)collide();
                raw = !checked;
                if (checked) Access::template alias_write<T>(cpu, data, T(0x13579bdf));
                else *address(data, true) = T(0x13579bdf);
                raw = true;
            }
            if (phase == 3) {
                raw = !checked; // checked access is allowed while owner policy is SLOW
                const T v = checked ? Access::template alias_read<T>(cpu, collision) : collide();
                raw = true;
                if (v != T(0x76543210)) std::abort();
            }
            (void)X86::host_mmu::page_table_write_fault(pte);
            // Phase5 edits both PFN and W without INVLPG. The surviving old
            // mapping/permissions are authoritative until explicit invalidation.
            put(pte, phase == 5 ? other | 0x45
                               : data | (clear_dirty || phase == 4 ? 0x07 : 0x47));
            if (phase == 2) (void)collide();
            alias_result out;
            out.live = cpu.host_mmu_translation_live(data, pt);
            out.mapped = cpu.host_mmu_mapping_flags[data >> 12] != 0;
            // In phases3/6 BOTH final accesses are raw: an earlier checked access
            // must not change the lifetime observed by an unrelated later cell.
            const bool final_checked = checked && phase != 3 && phase != 6;
            raw = !final_checked;
            if (write) {
                if (final_checked) Access::template alias_write<T>(cpu, data, T(0x2468ace0));
                else *address(data, true) = T(0x2468ace0);
                T v; std::memcpy(&v, pc.ram_at(data), sizeof v); out.value = v;
            } else out.value = final_checked
                ? Access::template alias_read<T>(cpu, data) : *address(data, false);
            raw = true;
            out.ad = *pc.ram_at(pte) & 0x60;
            Access::alias_invalidate(cpu, data);
            const T after_invalidate = *address(data, false);
            out.invalidated_a = (*pc.ram_at(pte) & 0x20) != 0;
            if (phase == 5)
                out.remap_ok = after_invalidate == T(0x76543210) &&
                    !(cpu.host_mmu_permissions[data >> 12] & 2);
            return out;
        });
    });
}

template<class T> bool alias_matrix() {
    for (bool write : {false, true}) for (u32 phase = 0; phase < 7; ++phase)
    for (bool clear_dirty : {false, true}) {
        if (phase == 4 && (!write || clear_dirty)) continue;
        if (phase == 5 && clear_dirty) continue;
        const auto raw = alias_case<T>(false, write, phase, clear_dirty);
        const auto checked = alias_case<T>(true, write, phase, clear_dirty);
        if (raw != checked || !raw.invalidated_a || !raw.remap_ok ||
            raw.value != T(write ? 0x2468ace0 : 0x13579bdf) ||
            (phase == 4 && raw.ad != 0x40)) {
            std::fprintf(stderr,
                "checked-alias mismatch width=%zu write=%u phase=%u clear-D=%u "
                "AD=%02x/%02x owner=%u/%u mapped=%u/%u value=%08x/%08x\n",
                sizeof(T), write, phase, clear_dirty, raw.ad, checked.ad, raw.live,
                checked.live, raw.mapped, checked.mapped, raw.value, checked.value);
            return false;
        }
    }
    return true;
}

int run_checked_alias_contract() {
#if defined(PC_CI_HOST_MMU_SOLE_TRANSLATION)
    if (!alias_matrix<u8>() || !alias_matrix<u16>() || !alias_matrix<u32>()) return 1;
    std::puts("PC checked/raw alias lifetime: 69 paired cases PASS");
#endif
    return 0;
}
} // namespace
