// Included in x86_region_test_access. The existing decoded CI body is the
// differential oracle; independent assertions cover no-publication/raw retries.
    static bool segment_regs_equal(const REGS &a, const REGS &b) {
        // REGS and its nested tables contain padding. Compare every named
        // architectural field, not uninitialized padding in C++ copies.
        return !memcmp(&a.EAX, &b.EAX, 32) && a.CS == b.CS && a.DS == b.DS &&
            a.SS == b.SS && a.ES == b.ES && a.FS == b.FS && a.GS == b.GS &&
            a.EIP == b.EIP && a.F.pack() == b.F.pack() &&
            a.CR0 == b.CR0 && a.CR2 == b.CR2 && a.CR3 == b.CR3 && a.CR4 == b.CR4 &&
            a.DR0 == b.DR0 && a.DR1 == b.DR1 && a.DR2 == b.DR2 && a.DR3 == b.DR3 &&
            a.DR6 == b.DR6 && a.DR7 == b.DR7 &&
            a.GDTR.base == b.GDTR.base && a.GDTR.limit == b.GDTR.limit &&
            a.IDTR.base == b.IDTR.base && a.IDTR.limit == b.IDTR.limit &&
            a.LDTR.sel == b.LDTR.sel && a.LDTR.base == b.LDTR.base && a.LDTR.limit == b.LDTR.limit &&
            a.TR.sel == b.TR.sel && a.TR.base == b.TR.base && a.TR.limit == b.TR.limit;
    }

    static bool direct_segment_family(core<V> &cpu, core<V> &reference,
                                      u8 *mem, u8 *reference_mem, u64 &cases) {
        constexpr u16 forms[]{0x06,0x07,0x0E,0x16,0x17,0x1E,0x1F,0x8C,0x8E,
            0xC4,0xC5,0x100,0x102,0x103,0x1A0,0x1A1,0x1A8,0x1A9,0x1B2,0x1B4,0x1B5};
        constexpr u16 selectors[]{0,0x10,0x18,0x20,0x28,0x33,0x3C,0x40};
        bool ok = true;
        u64 faults = 0, unpublished = 0;
        for (u16 code : forms) for (bool memory : {false,true})
        for (bool wide : {false,true}) for (bool address32 : {false,true})
        for (u8 mode = 0; mode < 4; ++mode) for (u8 sub = 0; sub < 8; ++sub)
        for (u32 trial = 0; trial < std::size(selectors); ++trial) {
            if (!ok) continue;
            const bool stack = code < 0x20 || code == 0x1A0 || code == 0x1A1 ||
                               code == 0x1A8 || code == 0x1A9;
            const bool pointer = code == 0xC4 || code == 0xC5 || code == 0x1B2 ||
                                 code == 0x1B4 || code == 0x1B5;
            const bool grouped = code == 0x8C || code == 0x8E || code == 0x100;
            if (stack && (memory || sub)) continue;
            if (!grouped && !stack && sub != (trial & 7)) continue;
            const u32 pl = mode == 1 ? 3 : 0;
            const bool pm = mode != 2, raw = mode == 1;
            const u16 selector = selectors[trial] | (trial == 1 ? pl : 0);
            const u32 off = trial & 1 ? 0x8FFF : 0x8000;
            const u32 value = 0x98765432u;
            memset(mem + 0x2000, 0, 0xA000);
            const u8 code_desc[]{0xFF,0xFF,0,0,0,0x9B,0xCF,0};
            const u8 data_desc[]{0xFF,0xFF,0,0,0,u8(0x93 | (pl << 5)),0xCF,0};
            const u8 ldt_desc[]{0xFF,0,0,0x60,0,0x82,0,0};
            const u8 tss_desc[]{0xFF,0,0,0x70,0,0x89,0,0};
            memcpy(mem + 0x2008, code_desc, 8); memcpy(mem + 0x2010, data_desc, 8);
            memcpy(mem + 0x2018, ldt_desc, 8); memcpy(mem + 0x2020, data_desc, 8);
            mem[0x2025] &= ~1; // first-Accessed write, unlike the warm selector at 0x10
            memcpy(mem + 0x2028, tss_desc, 8);
            memcpy(mem + 0x2030, code_desc, 8); mem[0x2035] = 0xFB; // readable DPL3 code
            memcpy(mem + 0x2038, data_desc, 8); mem[0x203D] = 0x93; // ring-0 exception stack
            memcpy(mem + 0x6038, data_desc, 8);
            const u32 esp0 = 0xB000, ss0 = 0x38;
            memcpy(mem + 0x7004, &esp0, 4); memcpy(mem + 0x7008, &ss0, 4);
            for (u32 vector = 0; vector < 32; ++vector) {
                const u32 handler = 0x4000 + vector * 32;
                const u8 gate[]{u8(handler),u8(handler >> 8),8,0,0,0x8E,0,0};
                memcpy(mem + 0x3000 + vector * 8, gate, 8);
                memcpy(mem + vector * 4, &handler, 4);
            }
            if (pointer) {
                memcpy(mem + off, &value, wide ? 4 : 2);
                memcpy(mem + off + (wide ? 4 : 2), &selector, 2);
            } else memcpy(mem + off, &selector, 2);
            memcpy(mem + 0xA000, &selector, 2);
            memcpy(reference_mem, mem, 0xC000);
            for (auto *c : {&cpu,&reference}) {
                c->extended_mode_key_enabled = raw;
                c->software_mmu_enabled = true;
                c->regs = REGS{};
                c->regs.CR0 = pm ? 0x80000001u : 0x10;
                c->regs.CR3 = 0x10000;
                c->regs.EIP = 0x1234; c->regs.ESP = 0xA000;
                c->regs.CS = pm ? 8 | pl : 0;
                c->regs.SS = c->regs.DS = c->regs.ES = c->regs.FS = c->regs.GS = pm ? 16 | pl : 0;
                c->regs.GDTR.base = 0x2000; c->regs.GDTR.limit = 0x3F;
                c->regs.IDTR.base = pm ? 0x3000 : 0; c->regs.IDTR.limit = 0x7FF;
                c->regs.LDTR.sel = 0x18; c->regs.LDTR.base = 0x6000; c->regs.LDTR.limit = 0xFF;
                c->regs.TR.sel = 0x28; c->regs.TR.base = 0x7000; c->regs.TR.limit = 0xFF;
                c->regs.F.unpack(2 | ((trial * 0x9B) & 0xCD5));
                if (mode == 3) { c->regs.CR0 |= 1; c->regs.F.VM = 1; c->regs.F.IOPL = 3; }
                for (auto &seg : c->segd) {
                    seg.base = 0; seg.limit = 0xFFFFFFFFu; seg.db = true;
                    seg.valid = seg.wr = seg.flat = seg.flat_write = true;
                    seg.ed = false; seg.pl = pl;
                }
                c->segd[SEG_CS].db = address32;
                c->segd[SEG_SS].db = mode != 2;
                c->regs.EAX = c->regs.EBX = c->regs.EDX = c->regs.EBP = 0x11223344;
                c->regs.ECX = 0xFEDC0000u | selector;
                c->cached_chain_active = true; c->cached_chain_host_mmu = raw;
                c->cached_chain_force_checked = false; c->cached_chain_master_cycles = nullptr;
                c->active_cached_block = nullptr;
                c->rf_pending_clear = c->interrupt_inhibit = c->halted = c->shutdown = false;
                c->native_executing = c->native_code_write_ci_resume_exit_after_retry = false;
                c->virtual_end() = false; c->last_exception_type = core<V>::ET_BENIGN;
                c->d.delivering = false; c->cycles = 100;
                c->invalidate_tlb(0x2000); c->invalidate_tlb(0x6000);
                if (pm && (trial & 1)) { c->sys_rd32(0x2000); c->sys_rd32(0x6000); }
                c->native_mask_refresh();
            }
            typename core<V>::decoded_cell_build build{};
            build.opcode = code < 256 ? code : 0x0F; build.opcode2 = code & 255;
            build.osize32 = wide; build.asize32 = build.ea.address32 = address32;
            build.modrm = (memory ? 0 : 0xC0) | (sub << 3) | 1;
            build.subop = sub; build.ea.is_reg = !memory;
            build.has_modrm = build.has_ea = !stack;
            build.ea.base = build.ea.index = 0xFF;
            build.ea.default_seg = SEG_DS; build.ea.displacement = off;
            build.length = 4; build.modeled_cycles = 7;
            auto selected = cpu.resolve_segment_exec(build);
            if (!selected || cpu.resolve_cell_exec(build) != selected) {
                printf("FAIL segment selection code=%03x sub=%u memory=%u\n", code, sub, memory);
                ok = false; break;
            }
            typename core<V>::decoded_cell cells[2]{}, old_cells[2]{};
            cells[0] = old_cells[0] = build; cells[0].exec = selected;
            old_cells[0].exec = reference.resolve_generic_cell_exec(build);
            cells[1].exec = old_cells[1].exec = &direct_tail_stop;
            cpu.d.start_IP = 0xBAD00000; cpu.start_regs.EIP = 0xBAD00001;
            cpu.executing_cell = &cells[1]; cpu.immediate_index = 99;
            std::array<u8, sizeof(cpu.d)> saved{};
            memcpy(saved.data(), &cpu.d, sizeof(cpu.d));
            const bool old_fault = direct_system_execute(reference, old_cells);
            const bool new_fault = direct_system_execute(cpu, cells);
            ++cases; faults += new_fault;
            ok = old_fault == new_fault && segment_regs_equal(cpu.regs, reference.regs) &&
                cpu.cycles == reference.cycles && cpu.interrupt_inhibit == reference.interrupt_inhibit &&
                cpu.cached_chain_host_mmu == reference.cached_chain_host_mmu &&
                cpu.native_state_mask == reference.native_state_mask &&
                cpu.cached_chain_force_checked == reference.cached_chain_force_checked &&
                !memcmp(mem, reference_mem, 0xC000);
            for (u32 seg = 0; seg < 6; ++seg) {
                const auto &a = cpu.segd[seg], &b = reference.segd[seg];
                ok &= a.base == b.base && a.limit == b.limit && a.db == b.db &&
                      a.wr == b.wr && a.ed == b.ed && a.valid == b.valid &&
                      a.flat == b.flat && a.flat_write == b.flat_write && a.pl == b.pl;
            }
            const bool register_copy = code == 0x8C && !memory && sub < 6;
            const bool warm_segment_load = code == 0x8E && !memory && sub != SEG_CS &&
                                           sub != SEG_SS && sub < 6 && trial == 1 && mode < 2;
            if (!new_fault && (register_copy || warm_segment_load)) {
                ++unpublished;
                ok &= cpu.executing_cell == &cells[1] && cpu.immediate_index == 99 &&
                    !memcmp(saved.data(), &cpu.d, sizeof(cpu.d));
            }
            if (!ok) {
                const auto *a = reinterpret_cast<const u8 *>(&cpu.regs);
                const auto *b = reinterpret_cast<const u8 *>(&reference.regs);
                for (u32 n = 0; n < sizeof(REGS); ++n) if (a[n] != b[n])
                    printf("segment REGS byte %u: %02x/%02x\n", n, a[n], b[n]);
                for (u32 n = 0; n < 0xC000; ++n) if (mem[n] != reference_mem[n]) {
                    printf("segment memory %08x: %02x/%02x\n", n,mem[n],reference_mem[n]); break;
                }
                printf("FAIL direct segment code=%03x sub=%u mem=%u wide=%u a32=%u mode=%u trial=%u "
                           "fault=%u/%u eip=%08x/%08x flags=%08x/%08x cycles=%llu/%llu\n",
                           code,sub,memory,wide,address32,mode,trial,new_fault,old_fault,
                           cpu.regs.EIP,reference.regs.EIP,cpu.regs.F.pack(),reference.regs.F.pack(),
                           (unsigned long long)cpu.cycles,(unsigned long long)reference.cycles);
            }
            cpu.executing_cell = reference.executing_cell = nullptr;
            cpu.cached_chain_active = reference.cached_chain_active = false;
        }
        cpu.cached_chain_active = reference.cached_chain_active = false;
        cpu.executing_cell = reference.executing_cell = nullptr;
        printf("direct segment: %llu cases, %llu faults, %llu no-publication checks\n",
               (unsigned long long)cases,(unsigned long long)faults,(unsigned long long)unpublished);
        // 11 stack forms *128, 3 grouped forms *2048, 7 other forms *256.
        // Require the entire enumerated matrix, not a guessed lower bound.
        return ok && cases == 9344 && unpublished == 800;
    }

#if defined(__APPLE__) && defined(__aarch64__)
    static bool direct_segment_raw_faults(core<V> &cpu, u8 *mem, u64 &cases) {
        constexpr size_t bytes = 0x10000;
        auto *window = el1_test_memory::anonymous(bytes, PROT_READ | PROT_WRITE);
        auto *old_read = cpu.host_mmu_window, *old_write = cpu.host_mmu_write_window;

        cpu.host_mmu_window = cpu.host_mmu_write_window = window;

        el1_test_memory::push_handler(&direct_control_fault, nullptr);
        const u8 data_desc[]{0xFF,0xFF,0,0,0,0xF3,0xCF,0};
        memcpy(mem + 0x2010, data_desc, 8);
        std::array<u8, bytes> initial{}, expected{};
        bool ok = true;
        for (u16 code : {0x06,0x0E,0x16,0x1E,0x1A0,0x1A8,0x07,0x17,0x1F,
                         0x1A1,0x1A9,0x8C,0x8E,0xC4,0xC5,0x1B2,0x1B4,0x1B5})
        for (bool wide : {false,true}) for (bool fallback : {false,true}) {
            if (!ok) continue;
            const bool pointer = code == 0xC4 || code == 0xC5 || code >= 0x1B2;
            const bool memory = pointer || code == 0x8C || code == 0x8E;
            const bool push = !memory && !(code & 1);
            const u32 width = wide ? 4 : 2, off = pointer ? 0xC000 - width : 0xC000;
            initial.fill(0);
            const u16 selector = 0x13;
            const u32 value = 0x1234ABCD;
            if (pointer) memcpy(initial.data() + off, &value, width);
            memcpy(initial.data() + 0xC000, &selector, 2);
            typename core<V>::decoded_cell_build build{};
            build.opcode = code < 256 ? code : 0x0F; build.opcode2 = code & 255;
            build.osize32 = wide; build.asize32 = build.ea.address32 = true;
            build.modrm = (3 << 3) | 1; build.subop = 3; build.ea.is_reg = false;
            build.has_modrm = build.has_ea = memory;
            build.ea.base = build.ea.index = 0xFF;
            build.ea.default_seg = SEG_DS; build.ea.displacement = off;
            build.length = 4; build.modeled_cycles = 3;
            cpu.regs = REGS{};
            cpu.regs.CR0 = 0x80000001; cpu.regs.CR3 = 0x10000;
            cpu.regs.CS = 11;
            cpu.regs.SS = cpu.regs.DS = cpu.regs.ES = cpu.regs.FS = cpu.regs.GS = 19;
            cpu.regs.GDTR.base = 0x2000; cpu.regs.GDTR.limit = 0x17;
            for (auto &seg : cpu.segd) {
                seg.base = 0; seg.limit = 0xFFFFFFFFu; seg.ed = false; seg.pl = 3;
                seg.flat = seg.flat_write = seg.valid = seg.wr = seg.db = true;
            }
            for (u32 r = 0; r < 8; ++r) *cpu.reg32[r] = 0x12344000u + r * 17;
            cpu.regs.ESP = push ? 0xC000 + width : 0xC000;
            cpu.regs.F.unpack(2); cpu.regs.EIP = 0x456789AB; cpu.cycles = 100;
            cpu.extended_mode_key_enabled = !fallback;
            cpu.software_mmu_enabled = true;
            cpu.cached_chain_active = cpu.cached_chain_host_mmu = true;
            cpu.cached_chain_force_checked = cpu.rf_pending_clear = false;
            cpu.native_executing = cpu.native_code_write_ci_resume_exit_after_retry = false;
            cpu.interrupt_inhibit = false; cpu.virtual_end() = false;
            cpu.native_mask_refresh();
            auto exec = cpu.resolve_cell_exec(build);
            cpu.extended_mode_key_enabled = true;
            ok &= ((build.ci_required_mask & core<V>::NSM_HOST_MMU) != 0) == !fallback;
            const REGS before = cpu.regs;
            typename core<V>::decoded_cell cells[2]{};
            cells[0] = build; cells[0].exec = exec; cells[1].exec = &direct_tail_stop;
            memcpy(window, initial.data(), bytes);
            direct_test_entry(cpu, cells);
            const REGS after = cpu.regs;
            memcpy(expected.data(), window, bytes);
            cpu.regs = before; cpu.cycles = 100;
            cpu.cached_chain_host_mmu = true; cpu.interrupt_inhibit = false;
            cpu.native_mask_refresh();
            memcpy(window, initial.data(), bytes);
            cpu.d.start_IP = 0xBAD00000; cpu.start_regs.EIP = 0xBAD00001;
            cpu.executing_cell = &cells[1];
            direct_fault_cpu = &cpu; direct_fault_cell = cells;
            direct_fault_eip = before.EIP; direct_fault_flags = before.F.pack();
            memcpy(direct_fault_regs.data(), &before.EAX, 32);
            direct_fault_count = 0; direct_fault_ok = 1;
            if (el1_test_memory::mprotect(window + 0xC000, getpagesize(), PROT_NONE)) abort();
            direct_test_entry(cpu, cells);
            if (el1_test_memory::mprotect(window + 0xC000, getpagesize(), PROT_READ | PROT_WRITE)) abort();
            ++cases;
            ok &= direct_fault_count == 1 && direct_fault_ok && cpu.cycles == 103 &&
                  segment_regs_equal(cpu.regs, after) && !memcmp(window, expected.data(), bytes);
            if (!ok) {
                const auto *a = reinterpret_cast<const u8 *>(&cpu.regs);
                const auto *b = reinterpret_cast<const u8 *>(&after);
                for (u32 n = 0; n < sizeof(REGS); ++n) if (a[n] != b[n])
                    printf("raw segment REGS byte %u: %02x/%02x\n", n,a[n],b[n]);
                printf("FAIL segment raw fault code=%03x wide=%u fallback=%u faults=%d state=%d\n",
                       code,wide,fallback,int(direct_fault_count),int(direct_fault_ok));
            }
        }
        el1_test_memory::pop_handler(&direct_control_fault);
        cpu.host_mmu_window = old_read; cpu.host_mmu_write_window = old_write;

        cpu.cached_chain_active = false; cpu.executing_cell = nullptr;
        direct_fault_cpu = nullptr; direct_fault_cell = nullptr;
        el1_test_memory::munmap(window, bytes);
        printf("direct segment raw faults: %llu exact retries, state %s\n",
               (unsigned long long)cases,ok ? "correct" : "FAILED");
        return ok && cases == 72;
    }
#endif
