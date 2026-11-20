// Included inside x86_region_test_access. Compare direct cells with the decoded
// CI access policy, then independently test no publication and exact raw retry.
    static void far_fixture(core<V> &c, u32 mode, bool raw, bool stack32, bool address32) {
        const u8 pl = mode == 1 ? 3 : 0;
        c.regs = REGS{};
        c.regs.CR0 = mode == 2 ? 0x10 : 0x80000001;
        c.regs.CR3 = 0x10000;
        c.regs.CS = 8 | pl;
        c.regs.SS = c.regs.DS = c.regs.ES = c.regs.FS = c.regs.GS = 16 | pl;
        c.regs.EIP = 0x1234; c.regs.ESP = 0xA000;
        c.regs.GDTR.base = 0x2000; c.regs.GDTR.limit = 0x3F;
        c.regs.IDTR.base = mode == 2 ? 0 : 0x3000; c.regs.IDTR.limit = 0x7FF;
        c.regs.TR.sel = 0x28; c.regs.TR.base = 0x7000; c.regs.TR.limit = 0xFF;
        c.regs.F.unpack(2);
        if (mode == 3) { c.regs.F.VM = 1; c.regs.F.IOPL = 3; }
        for (auto &seg : c.segd) {
            seg.base = 0; seg.limit = 0xFFFFFFFFu; seg.db = true;
            seg.valid = seg.wr = seg.flat = seg.flat_write = true;
            seg.ed = false; seg.pl = pl;
        }
        c.segd[SEG_CS].db = address32; c.segd[SEG_SS].db = stack32;
        c.extended_mode_key_enabled = true;
        c.software_mmu_enabled = true;
        c.cached_chain_active = true; c.cached_chain_host_mmu = raw;
        c.cached_chain_force_checked = false; c.cached_chain_master_cycles = nullptr;
        c.active_cached_block = nullptr;
        c.rf_pending_clear = c.interrupt_inhibit = c.halted = c.shutdown = false;
        c.native_executing = c.native_code_write_ci_resume_exit_after_retry = false;
        c.virtual_end() = false; c.last_exception_type = core<V>::ET_BENIGN;
        c.d.delivering = false; c.cycles = 100;
        c.invalidate_tlb(0x2000); c.invalidate_tlb(0x7000);
        c.native_mask_refresh();
    }

    static bool direct_far_family(core<V> &cpu, core<V> &reference,
                                  u8 *mem, u8 *reference_mem, u64 &cases) {
        constexpr u16 forms[]{0x9A,0xEA,0xCA,0xCB,0xCC,0xCD,0xCE,0xCF,0x3FF,0x5FF};
        bool ok = true;
        u64 faults = 0, unpublished = 0;
        for (u16 form : forms) for (bool wide : {false,true})
        for (bool address32 : {false,true}) for (u32 mode = 0; mode < 4; ++mode)
        for (bool stack32 : {false,true}) for (u32 trial = 0; trial < 12; ++trial) {
            if (!ok) continue;
            const u8 code = form & 255, sub = form >> 8;
            const bool raw = mode == 1, indirect = code == 0xFF;
            const bool ret = code == 0xCA || code == 0xCB || code == 0xCF;
            const bool call = code == 0x9A || form == 0x3FF;
            const u8 pl = mode == 1 ? 3 : 0;
            const u32 width = wide ? 4 : 2;
            const u16 release = code == 0xCA ? (trial == 9 ? width * 2 : trial & 1 ? 6 : 0) : 0;
            const u32 operand = trial & 1 ? 0x8FFF : 0x8000;
            const u32 esp = trial & 2 ? 0xAFFD : 0xA000;
            const u32 entry = !address32 && trial == 0 ? 0xABCDFFFEu : 0x1234u;
            const u32 target = trial == 7 ? 0x87654321 : 0x4567;
            u16 selector = 0x18 | pl;
            memset(mem, 0, 0xC000);
            const u8 code_desc[]{0xFF,0xFF,0,0,0,0x9B,0xCF,0};
            const u8 data_desc[]{0xFF,0xFF,0,0,0,0x93,0xCF,0};
            const u8 tss_desc[]{0xFF,0,0,0x70,0,0x89,0,0};
            memcpy(mem + 0x2008, code_desc, 8); memcpy(mem + 0x2010, data_desc, 8);
            memcpy(mem + 0x2018, code_desc, 8); mem[0x201D] |= pl << 5;
            memcpy(mem + 0x2028, tss_desc, 8);
            memcpy(mem + 0x2030, code_desc, 8); mem[0x2035] = 0xFB;
            memcpy(mem + 0x2038, data_desc, 8); mem[0x203D] = 0xF3;
            if (trial == 1) mem[0x201D] &= ~1; // first A write
            if (trial == 2) mem[0x201D] &= ~0x80; // absent
            if (trial == 3) mem[0x201D] &= ~8; // data, not code
            if (trial == 4) selector = 0;
            if (trial == 5) selector = 0x48; // out of table
            if (trial == 6) mem[0x201D] |= 4; // conforming
            if (trial == 7) { mem[0x201E] = 0x40; mem[0x2018] = 0xFF; mem[0x2019] = 0; }
            if (trial == 8) { // same-ring call gate, width different from opcode
                const u8 gate[]{0x67,0x45,u8(0x18 | pl),0,0,u8((wide ? 0x84 : 0x8C) | (pl << 5)),0,0};
                memcpy(mem + 0x2020, gate, 8); selector = 0x20 | pl;
            }
            if (trial == 9) { // inward gate; return forms instead restore an outer frame
                const u8 gate[]{0x67,0x45,8,0,2,0xEC,0,0};
                memcpy(mem + 0x2020, gate, 8); selector = ret ? 0x33 : 0x23;
            }
            if (trial == 10) selector = 0x28; // task descriptor
            const u32 esp0 = 0xB800, ss0 = 0x10;
            memcpy(mem + 0x7004, &esp0, 4); memcpy(mem + 0x7008, &ss0, 4);
            for (u32 v = 0; v < 32; ++v) {
                const u32 handler = 0x4000 + v * 32;
                const u8 gate[]{u8(handler),u8(handler >> 8),8,0,0,0xEE,0,0};
                memcpy(mem + 0x3000 + v * 8, gate, 8);
                memcpy(mem + v * 4, &handler, 4);
            }
            memcpy(mem + operand, &target, width);
            memcpy(mem + operand + width, &selector, 2);
            u32 frame[]{target,selector,0x3202,0xB400,0x3B,0x3B,0x3B,0x3B,0x3B};
            if (trial == 11) frame[2] |= 0x20000; // IRETD to V86 from CPL0
            if (ret && code != 0xCF) { frame[2] = 0xB400; frame[3] = 0x3B; }
            for (u32 n = 0; n < std::size(frame); ++n) memcpy(mem + esp + n * width, &frame[n], width);
            if (code == 0xCA && trial == 9) {
                memcpy(mem + esp + 2 * width + release, &frame[2], width);
                memcpy(mem + esp + 3 * width + release, &frame[3], width);
            }
            memcpy(reference_mem, mem, 0xC000);
            for (auto *c : {&cpu,&reference}) {
                far_fixture(*c, mode, raw, stack32, address32);
                c->regs.ESP = esp; c->regs.EIP = entry;
                c->regs.F.OF = trial & 1;
                if (trial == 10 && code == 0xCF) c->regs.F.NT = 1;
                c->sys_rd32(0x2018); // warm descriptor, with identical guest A bits
            }
            typename core<V>::decoded_cell_build build{};
            build.opcode = code; build.osize32 = wide;
            build.asize32 = build.ea.address32 = address32;
            build.modrm = (sub << 3) | (trial == 11 ? 0xC0 : 0); build.subop = sub;
            build.ea.is_reg = trial == 11; build.has_modrm = build.has_ea = indirect;
            build.ea.base = build.ea.index = 0xFF; build.ea.default_seg = SEG_DS;
            build.ea.displacement = indirect ? operand : selector;
            build.immediate0 = code == 0xCD ? 3 : code == 0xCA ? release : target;
            build.immediate_count = code == 0x9A || code == 0xEA ? 2 : 1;
            build.length = 7; build.modeled_cycles = 11;
            const auto selected = cpu.resolve_far_exec(build);
            if (!selected || cpu.resolve_cell_exec(build) != selected) { ok = false; break; }
            typename core<V>::decoded_cell cells[2]{}, old_cells[2]{};
            cells[0] = old_cells[0] = build; cells[0].exec = selected;
            old_cells[0].exec = reference.resolve_generic_cell_exec(build);
            cells[1].exec = old_cells[1].exec = &direct_tail_stop;
            cpu.d.start_IP = 0xBAD00000; cpu.start_regs.EIP = 0xBAD00001;
            cpu.executing_cell = &cells[1]; cpu.immediate_index = 99;
            std::array<u8,sizeof(cpu.d)> saved{}; memcpy(saved.data(), &cpu.d, sizeof(cpu.d));
            const bool old_fault = direct_system_execute(reference, old_cells);
            const bool new_fault = direct_system_execute(cpu, cells);
            ++cases; faults += new_fault;
            ok = old_fault == new_fault && segment_regs_equal(cpu.regs, reference.regs) &&
                cpu.cycles == reference.cycles && cpu.rf_pending_clear == reference.rf_pending_clear &&
                cpu.native_state_mask == reference.native_state_mask &&
                cpu.cached_chain_host_mmu == reference.cached_chain_host_mmu &&
                !memcmp(mem, reference_mem, 0xC000);
            for (u32 seg = 0; seg < 6; ++seg) {
                const auto &a = cpu.segd[seg], &b = reference.segd[seg];
                ok &= a.base == b.base && a.limit == b.limit && a.db == b.db &&
                    a.wr == b.wr && a.ed == b.ed && a.valid == b.valid && a.flat == b.flat &&
                    a.flat_write == b.flat_write && a.pl == b.pl;
            }
            if (!new_fault && trial == 0 && raw && stack32 &&
                (call || ret || code == 0xEA || form == 0x5FF || code == 0xCE)) {
                ++unpublished;
                ok &= cpu.executing_cell == &cells[1] && cpu.immediate_index == 99 &&
                    !memcmp(saved.data(), &cpu.d, sizeof(cpu.d));
                // Independent simple-transfer expectations, not just agreement
                // between two adapters of the shared semantic implementation.
                const u32 next = address32 ? entry + 7 : (entry & 0xFFFF0000u) | u16(entry + 7);
                ok &= cpu.regs.EIP == (code == 0xCE ? next : 0x4567);
                if (code != 0xCE) ok &= cpu.regs.CS == 0x1B;
                if (call) {
                    u32 pushed_ip = 0, pushed_cs = 0;
                    memcpy(&pushed_ip, mem + esp - width * 2, width);
                    memcpy(&pushed_cs, mem + esp - width, width);
                    const u32 return_ip = indirect ? next : entry + 7;
                    ok &= cpu.regs.ESP == esp - width * 2 &&
                        pushed_ip == (wide ? return_ip : u16(return_ip)) && pushed_cs == 11;
                } else if (ret) ok &= cpu.regs.ESP == esp + width * (code == 0xCF ? 3 : 2);
            }
            if (!ok) {
                for (u32 n = 0; n < 0xC000; ++n) if (mem[n] != reference_mem[n]) {
                    printf("far memory %08x: %02x/%02x\n",n,mem[n],reference_mem[n]); break;
                }
                printf("FAIL far form=%03x wide=%u a32=%u mode=%u s32=%u trial=%u faults=%u/%u "
                       "eip=%08x/%08x esp=%08x/%08x flags=%08x/%08x cycles=%llu/%llu\n",
                       form,wide,address32,mode,stack32,trial,new_fault,old_fault,
                       cpu.regs.EIP,reference.regs.EIP,cpu.regs.ESP,reference.regs.ESP,
                       cpu.regs.F.pack(),reference.regs.F.pack(),
                       (unsigned long long)cpu.cycles,(unsigned long long)reference.cycles);
            }
            cpu.cached_chain_active = reference.cached_chain_active = false;
            cpu.executing_cell = reference.executing_cell = nullptr;
        }
        printf("direct far: %llu cases, %llu faults, %llu no-publication checks\n",
               (unsigned long long)cases,(unsigned long long)faults,(unsigned long long)unpublished);
        return ok && cases == 3840 && unpublished == 32;
    }

#if defined(__APPLE__) && defined(__aarch64__)
    static bool direct_far_raw_faults(core<V> &cpu, u8 *mem, u64 &cases) {
        constexpr size_t bytes = 0x10000;
        auto *window = el1_test_memory::anonymous(bytes, PROT_READ | PROT_WRITE);
        auto *old_read = cpu.host_mmu_window, *old_write = cpu.host_mmu_write_window;

        cpu.host_mmu_window = cpu.host_mmu_write_window = window;

        el1_test_memory::push_handler(&direct_control_fault, nullptr);
        const u8 desc[]{0xFF,0xFF,0,0,0,0xFB,0xCF,0};
        memcpy(mem + 0x2018, desc, 8);
        std::array<u8,bytes> initial{}, expected{};
        bool ok = true;
        for (u16 form : {0x9A,0x3FF,0x5FF,0xCA,0xCB,0xCF})
        for (bool wide : {false,true}) for (u32 access = 0; access < 4; ++access) {
            const bool indirect = (form & 255) == 0xFF;
            const bool call = form == 0x9A || form == 0x3FF;
            const u32 accesses = form == 0x3FF ? 4 : form == 0xCF ? 3 : 2;
            if (!ok || access >= accesses) continue;
            const u32 width = wide ? 4 : 2;
            const bool operand_fault = indirect && access < 2;
            const u32 stack_access = indirect ? access - 2 : access;
            const u32 operand = operand_fault ? 0xC000 - access * width : 0x4000;
            const u32 esp = call ? (operand_fault ? 0x9000 : 0xC000 + width) :
                                   0xC000 - stack_access * width;
            const u32 protected_page = !operand_fault && call && stack_access == 1 ? 0x8000 : 0xC000;
            const u32 target = 0x4567, flags = 0x3202;
            const u16 selector = 0x1B;
            initial.fill(0);
            if (indirect) {
                memcpy(initial.data() + operand, &target, width);
                memcpy(initial.data() + operand + width, &selector, 2);
            }
            if (!call && !indirect) {
                memcpy(initial.data() + esp, &target, width);
                memcpy(initial.data() + esp + width, &selector, 2);
                memcpy(initial.data() + esp + width * 2, &flags, width);
            }
            far_fixture(cpu, 1, true, true, true);
            cpu.regs.ESP = esp; cpu.sys_rd32(0x2018);
            typename core<V>::decoded_cell_build build{};
            build.opcode = form & 255; build.subop = form >> 8;
            build.osize32 = wide; build.asize32 = build.ea.address32 = true;
            build.modrm = build.subop << 3; build.ea.is_reg = false;
            build.has_modrm = build.has_ea = indirect;
            build.ea.base = build.ea.index = 0xFF; build.ea.default_seg = SEG_DS;
            build.ea.displacement = indirect ? operand : selector;
            build.immediate0 = form == 0xCA ? 0 : target;
            build.length = 7; build.modeled_cycles = 11;
            typename core<V>::decoded_cell cells[2]{};
            const auto exec = cpu.resolve_cell_exec(build);
            cells[0] = build; cells[0].exec = exec; cells[1].exec = &direct_tail_stop;
            const REGS before = cpu.regs;
            memcpy(window, initial.data(), bytes);
            cpu.cycles = 100;
            direct_test_entry(cpu, cells);
            const u64 clean_cycles = cpu.cycles;
            const REGS after = cpu.regs; memcpy(expected.data(), window, bytes);
            cpu.regs = before; cpu.cycles = 100;
            cpu.cached_chain_host_mmu = true; cpu.rf_pending_clear = false;
            cpu.native_mask_refresh(); memcpy(window, initial.data(), bytes);
            cpu.d.start_IP = 0xBAD00000; cpu.start_regs.EIP = 0xBAD00001;
            cpu.executing_cell = &cells[1];
            direct_fault_cpu = &cpu; direct_fault_cell = cells;
            direct_fault_eip = before.EIP; direct_fault_flags = before.F.pack();
            memcpy(direct_fault_regs.data(), &before.EAX, 32);
            direct_fault_count = 0; direct_fault_ok = 1;
            if (el1_test_memory::mprotect(window + protected_page, getpagesize(), PROT_NONE)) abort();
            direct_test_entry(cpu, cells);
            if (el1_test_memory::mprotect(window + protected_page, getpagesize(), PROT_READ | PROT_WRITE)) abort();
            ++cases;
            ok &= direct_fault_count == 1 && direct_fault_ok && cpu.cycles == clean_cycles &&
                  segment_regs_equal(cpu.regs, after) && !memcmp(window, expected.data(), bytes);
            if (!ok) {
                u32 first_diff = bytes;
                for (u32 b = 0; b < bytes && first_diff == bytes; ++b)
                    if (window[b] != expected[b]) first_diff = b;
                printf("FAIL far raw form=%03x wide=%u access=%u faults=%d state=%d cycles=%llu/%llu "
                       "segments=%u eip=%08x/%08x esp=%08x/%08x flags=%08x/%08x mem@%x\n",
                       form, wide, access, int(direct_fault_count), int(direct_fault_ok),
                       (unsigned long long)cpu.cycles, (unsigned long long)clean_cycles,
                       segment_regs_equal(cpu.regs, after),
                       cpu.regs.EIP, after.EIP, cpu.regs.ESP, after.ESP, cpu.regs.F.pack(),
                       after.F.pack(), first_diff);
            }
        }
        el1_test_memory::pop_handler(&direct_control_fault);
        cpu.host_mmu_window = old_read; cpu.host_mmu_write_window = old_write;

        cpu.cached_chain_active = false; cpu.executing_cell = nullptr;
        direct_fault_cpu = nullptr; direct_fault_cell = nullptr;
        el1_test_memory::munmap(window, bytes);
        printf("direct far raw: %llu exact retries, state %s\n", (unsigned long long)cases,ok ? "correct" : "FAILED");
        return ok && cases == 30;
    }
#endif
