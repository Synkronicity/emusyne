template<variants V>
void core<V>::configure_ci_watch(const ci_watch_config &options) {
    ci_watch_options = options;
    ci_watch_physical_initialized = false;
    ci_watch_physical_available = false;
    ci_watch_physical_previous = 0;
    ci_watch_physical_records = 0;
    ci_watch_active = options.eax.has_value() || options.instruction_eip.has_value() ||
        (options.physical_byte.has_value() && options.physical_record_limit != 0);
}

template<variants V>
__attribute__((noinline)) void core<V>::ci_value_watch(const decoded_cell *cell, u32 instruction_eip,
                                                     u32 current_cost) {
    const u32 fallthrough = instruction_eip + cell->length;
    const u32 observed_eip = cell->deferred_eip
        ? (traits::isa386 && segd[SEG_CS].db ? fallthrough
            : (instruction_eip & 0xFFFF0000u) | static_cast<u16>(fallthrough))
        : regs.EIP;
    u64 observed_cycles = cpu_clock();
    if constexpr (traits::timing_p5 || traits::timing_p6) {
        if (cached_chain_active && !native_executing)
            observed_cycles = ci_instruction_cycles(cell) +
                (current_cost == UINT32_MAX ? cell->modeled_cycles : current_cost);
    }
    const auto &watch = ci_watch_options;
    const u64 master = cached_chain_master_cycles ? *cached_chain_master_cycles : 0;
    if (observed_cycles < watch.cpu_cycle_from || master < watch.master_cycle_from) return;
    if (watch.physical_byte && ci_watch_physical_records < watch.physical_record_limit) {
        const u32 physical_byte = *watch.physical_byte;
        const u8 *const host = ram_at(physical_byte, 1);
        const u8 observed = host ? *host : 0xff;
        const bool available = host != nullptr;
        if (!ci_watch_physical_initialized || available != ci_watch_physical_available ||
            observed != ci_watch_physical_previous) {
            fprintf(stderr,
                    "[x86-ci-physical-byte-watch] phys=%08x previous=%02x observed=%02x ram=%u "
                    "instruction=%04x:%08x next=%08x op=%02x op2=%02x modrm=%02x "
                    "cell=%u cpu=%llu master=%llu\n",
                    physical_byte, ci_watch_physical_initialized ? ci_watch_physical_previous : 0xff, observed, available,
                    regs.CS, instruction_eip, observed_eip, cell->opcode, cell->opcode2, cell->modrm,
                    cached_cell_index, static_cast<unsigned long long>(observed_cycles),
                    static_cast<unsigned long long>(master));
            fflush(stderr);
            ci_watch_physical_initialized = true;
            ci_watch_physical_available = available;
            ci_watch_physical_previous = observed;
            ++ci_watch_physical_records;
        }
    }
    if (!watch.eax && !watch.instruction_eip) {
        if (ci_watch_physical_records >= watch.physical_record_limit) ci_watch_active = false;
        return;
    }
    if ((watch.eax && regs.EAX != *watch.eax) ||
        (watch.instruction_eip && instruction_eip != *watch.instruction_eip)) return;
    const u32 scratch_linear = segd[d.ea_seg].base + d.ea_off;
    const u32 scratch_physical = host_mmu_mapped_physical(scratch_linear);
    const decoded_ea &ea = cell->ea;
    u32 actual_off = static_cast<u32>(ea.displacement);
    if (!ea.is_reg) {
        if (ea.base != 0xFF)
            actual_off += ea.address32 ? *reg32[ea.base] : *reg16[ea.base];
        if (ea.index != 0xFF) {
            const u32 index = ea.address32 ? *reg32[ea.index] : *reg16[ea.index];
            actual_off += index << ea.scale;
        }
        if (!ea.address32) actual_off &= 0xFFFF;
    }
    const u32 actual_seg = cell->seg_override < 0
        ? static_cast<u32>(ea.default_seg) : static_cast<u32>(cell->seg_override);
    const u32 actual_linear = segd[actual_seg].base + actual_off;
    u32 actual_physical = UINT32_MAX;
    if (!ea.is_reg) (void)peek_translate(actual_linear, actual_physical);
    fprintf(stderr,
            "[x86-ci-value-watch] value=%08x instruction=%04x:%08x next=%08x "
            "op=%02x op2=%02x modrm=%02x cycles=%llu master=%llu "
            "scratch=%u:%08x/%08x/%08x reconstructed=%u:%08x/%08x/%08x\n"
            "[x86-ci-value-watch] eax=%08x ebx=%08x ecx=%08x edx=%08x esi=%08x "
            "edi=%08x ebp=%08x esp=%08x flags=%08x\n",
            regs.EAX, regs.CS, instruction_eip, observed_eip, cell->opcode, cell->opcode2, cell->modrm,
            static_cast<unsigned long long>(observed_cycles),
            static_cast<unsigned long long>(master),
            d.ea_seg, d.ea_off, scratch_linear, scratch_physical,
            actual_seg, actual_off, actual_linear, actual_physical,
            regs.EAX, regs.EBX, regs.ECX, regs.EDX, regs.ESI, regs.EDI,
            regs.EBP, regs.ESP, regs.F.pack());
    fprintf(stderr, "[x86-ci-value-watch] cr0=%08x cr3=%08x cr4=%08x cpl=%u "
                    "access-override=%u raw=%u checked=%u cs=%04x ss=%04x ds=%04x\n",
            regs.CR0, regs.CR3, regs.CR4, cpl(), access_cpl_active(),
            cached_chain_host_mmu, cached_chain_force_checked, regs.CS, regs.SS, regs.DS);
    for (u32 n = 0; n < 6; ++n) {
        const auto &s = segd[n];
        fprintf(stderr, "[x86-ci-value-watch] seg=%u base=%08x limit=%08x "
                        "db=%u wr=%u ed=%u flat=%u flatw=%u valid=%u pl=%u\n",
                n, s.base, s.limit, s.db, s.wr, s.ed, s.flat, s.flat_write, s.valid, s.pl);
    }
    if (watch.linear) {
        const u32 linear = *watch.linear;
        const u32 page = linear >> 12;
        const u32 pde_a = (regs.CR3 & 0xFFFFF000u) + ((linear >> 22) << 2);
        const u32 pde = peek_phys32(pde_a);
        const u32 pte_a = large_page(pde) ? pde_a : (pde & 0xFFFFF000u) + ((page & 0x3FFu) << 2);
        const u32 pte = large_page(pde) ? pde : (pde & 1) ? peek_phys32(pte_a) : 0;
        u32 physical = UINT32_MAX;
        const bool present = peek_translate(linear, physical);
        fprintf(stderr, "[x86-ci-value-watch] page linear=%08x present=%u physical=%08x "
                        "pde=%08x:%08x pte=%08x:%08x host-flags=%02x host-perm=%02x "
                        "host-pte=%08x host-phys=%08x value=%08x\n",
                linear, present, physical, pde_a, pde, pte_a, pte,
                host_mmu_mapping_flags ? host_mmu_mapping_flags[page] : 0,
                host_mmu_permissions ? host_mmu_permissions[page] : 0,
                host_mmu_pte_address ? host_mmu_pte_address[page] : 0,
                host_mmu_mapped_physical(linear),
                present ? peek_phys32(physical) : 0);
        if (tlb) {
            const auto &entry = tlb[page & 2047];
            fprintf(stderr, "[x86-ci-value-watch] dtlb tag=%08x user=%08x phys=%08x "
                            "pte=%08x perm=%02x\n", entry.tag, entry.user_tag,
                    entry.physical_page, entry.pte_address, entry.permissions);
        }
    }
    fflush(stderr);
    std::_Exit(87);
}
