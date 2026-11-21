    inline static core<V> *system_io_cpu{};
    inline static u64 system_io_digest{};
    static void system_io_note(u16 port, u32 value, u32 width, bool write) {
        for (u64 part : {u64(port), u64(value), u64(width), u64(write),
                         u64(system_io_cpu->regs.EIP), system_io_cpu->cycles})
            system_io_digest = (system_io_digest ^ part) * 1099511628211ull;
    }

    static u8 system_in8(void *, u16 port) {
        const u8 value = port ^ 0xA5; system_io_note(port, value, 1, false); return value;
    }

    static u16 system_in16(void *, u16 port) {
        const u16 value = port ^ 0xABCD; system_io_note(port, value, 2, false); return value;
    }

    static u32 system_in32(void *, u16 port) {
        const u32 value = port ^ 0x87654321u; system_io_note(port, value, 4, false); return value;
    }

    static void system_out8(void *, u16 port, u8 value) { system_io_note(port, value, 1, true); }
    static void system_out16(void *, u16 port, u16 value) { system_io_note(port, value, 2, true); }
    static void system_out32(void *, u16 port, u32 value) { system_io_note(port, value, 4, true); }
    // Static storage survives the exception longjmp; these fixtures run sequentially.
    inline static u64 direct_system_master{};
    static bool direct_system_execute(core<V> &cpu, typename core<V>::decoded_cell *cell,
                                      bool single = false, bool preloaded = false) {
        auto *saved_master = cpu.cached_chain_master_cycles;
        direct_system_master = cpu.cycles;
        cpu.cached_chain_master_cycles = &direct_system_master;
        const bool faulted = X86_FAULT_SETJMP(cpu.fault_jmp) != 0;
        if (!faulted) {
            if (single) cpu.execute_decoded_cell_once(*cell);
            else if (preloaded) cell->exec(&cpu, cell);
            else direct_test_entry(cpu, cell);
        }
        cpu.end_ci_clock();
        cpu.cached_chain_master_cycles = saved_master;
        return faulted;
    }

    static bool direct_system_family(core<V> &cpu, core<V> &reference,
                                     u8 *mem, u8 *reference_mem, u64 &cases) {
        constexpr u32 opcodes[]{0x62,0x63,0xD4,0xD7,0xE4,0xE5,0xE6,0xE7,
            0xEC,0xED,0xEE,0xEF,0xF4,0xF6,0xF7,0xFA,0xFB,0x101,0x106,0x108,0x109,
            0x120,0x121,0x122,0x123,0x131,0x1A2};
        constexpr u32 values[]{0,1,2,3,0x7F,0x80,0xFFFF,0x80000000,0xFFFFFFFF};
        const auto old_in8 = cpu.in8, ref_in8 = reference.in8;
        const auto old_in16 = cpu.in16, ref_in16 = reference.in16;
        const auto old_in32 = cpu.in32, ref_in32 = reference.in32;
        const auto old_out8 = cpu.out8, ref_out8 = reference.out8;
        const auto old_out16 = cpu.out16, ref_out16 = reference.out16;
        const auto old_out32 = cpu.out32, ref_out32 = reference.out32;
        for (auto *c : {&cpu, &reference}) {
            c->in8 = &system_in8; c->in16 = &system_in16; c->in32 = &system_in32;
            c->out8 = &system_out8; c->out16 = &system_out16; c->out32 = &system_out32;
        }
        bool ok = true;
        u64 faults = 0, unpublished = 0, overflow_checks = 0, table_page_faults = 0;
        std::array<bool, 512> covered{};
        for (u32 code : opcodes) for (bool memory : {false, true})
        for (bool wide : {false, true}) for (bool address32 : {false, true})
        for (u8 mode : {0, 1, 2}) for (u8 sub = 0; sub < 8; ++sub)
        for (u32 trial = 0; trial < std::size(values); ++trial) {
            if (!ok) continue;
            const bool rm = code == 0x62 || code == 0x63 || code == 0xF6 || code == 0xF7 || code == 0x101;
            const bool crdr = code >= 0x120 && code <= 0x123;
            if (!rm && !crdr && (sub || memory)) continue;
            if ((code == 0x62 || code == 0x63) && sub != (trial & 7)) continue;
            if ((code == 0xF6 || code == 0xF7) && sub < 6) continue;
            const u32 pl = mode == 1 ? 3 : 0;
            const bool pm = mode != 2;
            const u32 value = values[trial];
            const bool table_fault = code == 0x101 && sub < 4 && memory && mode == 0 && trial == 8;
            const u32 off = table_fault ? 0x8FFC : trial & 1 ? 0x8FFF : 0x8000;
            // Both operand pages and the exception frame are identity mapped.
            memset(mem + 0x2000, 0, 0xA000);
            const u8 code_desc[]{0xFF,0xFF,0,0,0,u8(0x9A | (pl << 5)),0xCF,0};
            const u8 data_desc[]{0xFF,0xFF,0,0,0,u8(0x92 | (pl << 5)),0xCF,0};
            memcpy(mem + 0x2008, code_desc, 8); memcpy(mem + 0x2010, data_desc, 8);
            for (u32 vector = 0; vector < 32; ++vector) {
                const u32 handler = 0x4000 + vector * 32;
                const u8 gate[]{u8(handler),u8(handler >> 8),8,0,0,0x8E,0,0};
                memcpy(mem + 0x3000 + vector * 8, gate, 8);
                const u32 real_vector = handler; // selector 0, IP=handler
                memcpy(mem + vector * 4, &real_vector, 4);
            }
            memcpy(mem + off, &value, 4);
            const u32 upper = value + 100;
            memcpy(mem + off + (wide ? 4 : 2), &upper, 4);
            memcpy(reference_mem, mem, 0xC000);
            u16 base_bytes{}; // what SGDT/SIDT leave at 0x8FFE when their base dword faults
            memcpy(&base_bytes, mem + 0x8FFE, sizeof base_bytes);
            const u32 table_pte = table_fault ? 0u : 0x9067u;
            memcpy(mem + 0x11024, &table_pte, 4); memcpy(reference_mem + 0x11024, &table_pte, 4);
            for (auto *c : {&cpu, &reference}) {
                c->extended_mode_key_enabled = mode == 1;
                c->software_mmu_enabled = true;
                c->regs = REGS{};
                c->regs.CR0 = pm ? 0x80000001u : 0x10;
                c->regs.CR3 = 0x10000;
                c->regs.CR4 = trial & 1 ? 4 : 0;
                c->regs.EIP = 0x1234;
                c->regs.ESP = 0xB000;
                c->regs.CS = pm ? 8 | pl : 0;
                c->regs.SS = c->regs.DS = pm ? 16 | pl : 0;
                c->regs.GDTR.base = 0x2000; c->regs.GDTR.limit = 0x17;
                c->regs.IDTR.base = pm ? 0x3000 : 0; c->regs.IDTR.limit = 0x7FF;
                c->regs.F.unpack(2 | ((trial * 0x9B) & 0xCD5));
                c->regs.F.IOPL = (trial & 1) ? 3 : 0;
                for (auto &seg : c->segd) {
                    seg.base = 0; seg.limit = 0xFFFFFFFFu; seg.db = true;
                    seg.valid = seg.wr = seg.flat = seg.flat_write = true;
                    seg.ed = false; seg.pl = pl;
                }
                c->segd[SEG_CS].db = address32;
                c->regs.EAX = trial & 1 ? 0x87654321 : value;
                c->regs.EDX = trial == 7 ? 0x80000000u : trial & 3;
                c->regs.ECX = value; c->regs.EBX = 0x8000;
                c->regs.ESI = c->regs.EDI = c->regs.EBP = value;
                // Select ECX as the divisor/control input, exercising zero and +/- edges.
                if (crdr && code == 0x123 && (sub == 5 || sub == 7)) c->regs.ECX &= ~0xFFu;
                c->tsc_offset = 0xFEDCBA9800000000ull;
                c->cached_chain_active = true;
                c->cached_chain_host_mmu = mode == 1;
                c->cached_chain_force_checked = false;
                c->cached_chain_master_cycles = nullptr;
                c->active_cached_block = nullptr;
                c->rf_pending_clear = c->interrupt_inhibit = c->halted = c->shutdown = false;
                c->native_executing = false;
                c->native_code_write_ci_resume_exit_after_retry = false;
                c->virtual_end() = false;
                c->last_exception_type = core<V>::ET_BENIGN;
                c->d.delivering = false;
                c->cycles = 100;
                c->invalidate_tlb(0x9000);
                c->native_mask_refresh();
            }
            typename core<V>::decoded_cell_build build{};
            build.opcode = code < 256 ? code : 0x0F;
            build.opcode2 = code < 256 ? 0 : code & 255;
            build.osize32 = wide; build.asize32 = build.ea.address32 = address32;
            build.modrm = (memory ? 0 : 0xC0) | (sub << 3) | 1;
            build.subop = sub; build.ea.is_reg = !memory;
            build.has_modrm = build.has_ea = rm || crdr;
            build.ea.base = build.ea.index = 0xFF;
            build.ea.default_seg = SEG_DS; build.ea.displacement = off;
            build.immediate_count = 1; build.immediate0 = value;
            build.length = 4; build.modeled_cycles = 7;
            auto selected = cpu.resolve_system_exec(build);
            if (code == 0xD4 && static_cast<u8>(value)) {
                // Nonzero AAM must keep the existing no-fault scalar body;
                // adding a faulting family must not steal that specialization.
                if (selected || cpu.resolve_cell_exec(build) != cpu.resolve_scalar_exec(build)) {
                    printf("FAIL nonzero AAM lost scalar selection imm=%08x\n", value);
                    ok = false;
                    break;
                }
                ++cases;
                continue;
            }
            if (!selected || cpu.resolve_cell_exec(build) != selected) { ok = false; break; }
            covered[code] = true;
            typename core<V>::decoded_cell cells[2]{}, old_cells[2]{};
            cells[0] = old_cells[0] = build;
            cells[0].exec = selected;
            old_cells[0].exec = reference.resolve_generic_cell_exec(build);
            cells[1].exec = old_cells[1].exec = &direct_tail_stop;
            cpu.d.start_IP = 0xBAD00000; cpu.start_regs.EIP = 0xBAD00001;
            cpu.executing_cell = &cells[1]; cpu.immediate_index = 99;
            std::array<u8, sizeof(cpu.d)> saved_decode{};
            std::array<u8, sizeof(cpu.start_regs)> saved_restart{};
            memcpy(saved_decode.data(), &cpu.d, sizeof(cpu.d));
            memcpy(saved_restart.data(), &cpu.start_regs, sizeof(cpu.start_regs));
            auto *raw_read = cpu.host_mmu_window, *raw_write = cpu.host_mmu_write_window;
            auto *ref_raw_read = reference.host_mmu_window, *ref_raw_write = reference.host_mmu_write_window;
            if (table_fault) {
                // This test exercises actual guest #PF delivery through the checked service.
                // The separate protected-host tests exercise raw mapping repair and exact-PC retry.
                cpu.host_mmu_window = cpu.host_mmu_write_window = nullptr;
                reference.host_mmu_window = reference.host_mmu_write_window = nullptr;
            }
            system_io_cpu = &reference; system_io_digest = 0;
            const bool old_fault = direct_system_execute(reference, old_cells);
            const u64 old_io = system_io_digest;
            system_io_cpu = &cpu; system_io_digest = 0;
            const bool new_fault = direct_system_execute(cpu, cells);
            cpu.host_mmu_window = raw_read; cpu.host_mmu_write_window = raw_write;
            reference.host_mmu_window = ref_raw_read; reference.host_mmu_write_window = ref_raw_write;
            ++cases; faults += new_fault;
            ok = old_fault == new_fault && cpu.regs.EIP == reference.regs.EIP &&
                cpu.regs.CS == reference.regs.CS && cpu.regs.F.pack() == reference.regs.F.pack() &&
                !memcmp(&cpu.regs.EAX, &reference.regs.EAX, 32) &&
                cpu.regs.CR0 == reference.regs.CR0 && cpu.regs.CR2 == reference.regs.CR2 &&
                cpu.regs.CR3 == reference.regs.CR3 && cpu.regs.CR4 == reference.regs.CR4 &&
                cpu.regs.DR0 == reference.regs.DR0 && cpu.regs.DR1 == reference.regs.DR1 &&
                cpu.regs.DR2 == reference.regs.DR2 && cpu.regs.DR3 == reference.regs.DR3 &&
                cpu.regs.DR6 == reference.regs.DR6 && cpu.regs.DR7 == reference.regs.DR7 &&
                cpu.regs.GDTR.base == reference.regs.GDTR.base && cpu.regs.GDTR.limit == reference.regs.GDTR.limit &&
                cpu.regs.IDTR.base == reference.regs.IDTR.base && cpu.regs.IDTR.limit == reference.regs.IDTR.limit &&
                cpu.interrupt_inhibit == reference.interrupt_inhibit && cpu.halted == reference.halted &&
                cpu.shutdown == reference.shutdown && cpu.cycles == reference.cycles &&
                !memcmp(mem, reference_mem, 0xC000) && old_io == system_io_digest;
            if (!new_fault) ok &= cpu.cycles == 107;
            if (code == 0x101 && !memory && (sub < 4 || sub == 7))
                ok &= new_fault && cpu.regs.EIP == 0x40C0; // memory-only encodings: #UD
            if (table_fault) {
                ++table_page_faults;
                u32 saved_ip{}; memcpy(&saved_ip, mem + cpu.regs.ESP + 4, 4);
                ok &= new_fault && cpu.regs.EIP == 0x41C0 && cpu.regs.CR2 == 0x9000 && saved_ip == 0x1234;
                if (sub >= 2) ok &= cpu.regs.GDTR.base == 0x2000 && cpu.regs.GDTR.limit == 0x17 &&
                                    cpu.regs.IDTR.base == 0x3000 && cpu.regs.IDTR.limit == 0x7FF;
                else {
                    // The limit word is stored; the base dword (Intel SDM SGDT DEST[16:47],
                    // as 86Box writes it) reaches the absent page and faults as one access.
                    u32 stored_prefix{}; memcpy(&stored_prefix, mem + 0x8FFC, 4);
                    ok &= stored_prefix == ((sub == 0 ? 0x17u : 0x7FFu) |
                                            (static_cast<u32>(base_bytes) << 16));
                }
            }
            const bool io = (code >= 0xE4 && code <= 0xE7) || (code >= 0xEC && code <= 0xEF);
            const bool plain = !memory && code != 0xD7 && code != 0x101 &&
                (!io || !pm || pl <= cpu.regs.F.IOPL);
            // Control-state changes can deliberately terminate the owner and publish
            // recovery state. The ordinary continuing body must remain unpublished.
            if (ok && !new_fault && plain && !cpu.virtual_end()) {
                ++unpublished;
                ok &= cpu.executing_cell == &cells[1] && cpu.immediate_index == 99 &&
                    !memcmp(saved_decode.data(), &cpu.d, sizeof(cpu.d)) &&
                    !memcmp(saved_restart.data(), &cpu.start_regs, sizeof(cpu.start_regs));
            }
            if (!ok) printf("FAIL direct system op=%03x m=%u o32=%u a32=%u mode=%u sub=%u trial=%u "
                           "fault=%u/%u eip=%08x/%08x flags=%08x/%08x cycles=%llu/%llu io=%llx/%llx\n",
                code, memory, wide, address32, mode, sub, trial, new_fault, old_fault,
                cpu.regs.EIP, reference.regs.EIP, cpu.regs.F.pack(), reference.regs.F.pack(),
                (unsigned long long)cpu.cycles, (unsigned long long)reference.cycles,
                (unsigned long long)system_io_digest, (unsigned long long)old_io);
            cpu.executing_cell = reference.executing_cell = nullptr;
            cpu.cached_chain_active = reference.cached_chain_active = false;
        }
        // Independent INT64_MIN / -1 expectation: #DE, unchanged dividend/divisor,
        // and the saved instruction IP. This is also guarded in native emit_div32.
        if (ok) {
            for (auto *c : {&cpu, &reference}) {
                c->regs.CR0 = 0x10; c->regs.F.unpack(2); c->regs.CS = c->regs.SS = 0;
                c->segd[SEG_CS] = {0, 0xFFFFFFFFu, true}; c->segd[SEG_SS] = {0, 0xFFFF, false};
                c->regs.IDTR.base = 0; c->regs.IDTR.limit = 0x3FF;
                c->regs.EIP = 0x1234; c->regs.ESP = 0xB000;
                c->regs.EAX = 0; c->regs.EDX = 0x80000000; c->regs.ECX = 0xFFFFFFFF;
                c->cached_chain_active = true; c->rf_pending_clear = false;
                c->d.delivering = false; c->last_exception_type = core<V>::ET_BENIGN;
                c->cycles = 100;
            }
            typename core<V>::decoded_cell_build b{};
            b.opcode = 0xF7; b.subop = 7; b.modrm = 0xF9; b.ea.is_reg = true;
            b.has_modrm = b.has_ea = b.osize32 = b.asize32 = true; b.length = 2; b.modeled_cycles = 7;
            typename core<V>::decoded_cell cell = b;
            const u32 handler = 0x4000; memcpy(mem, &handler, 4);
            cell.exec = cpu.resolve_system_exec(b);
            const bool faulted = direct_system_execute(cpu, &cell);
            ++cases; ++overflow_checks;
            u16 saved_ip{}; memcpy(&saved_ip, mem + (cpu.regs.ESP & 0xFFFF), 2);
            ok &= faulted && cpu.regs.EIP == 0x4000 && cpu.regs.EAX == 0 &&
                  cpu.regs.EDX == 0x80000000 && cpu.regs.ECX == 0xFFFFFFFF && saved_ip == 0x1234;
            if (!ok) printf("FAIL direct IDIV INT64_MIN/-1 exception frame\n");
        }
        cpu.in8 = old_in8; cpu.in16 = old_in16; cpu.in32 = old_in32;
        cpu.out8 = old_out8; cpu.out16 = old_out16; cpu.out32 = old_out32;
        reference.in8 = ref_in8; reference.in16 = ref_in16; reference.in32 = ref_in32;
        reference.out8 = ref_out8; reference.out16 = ref_out16; reference.out32 = ref_out32;
        cpu.executing_cell = reference.executing_cell = nullptr;
        cpu.cached_chain_active = reference.cached_chain_active = false;
        const u32 restored_pte = 0x9067u;
        memcpy(mem + 0x11024, &restored_pte, 4); memcpy(reference_mem + 0x11024, &restored_pte, 4);
        const u32 forms = std::count(covered.begin(), covered.end(), true);
        printf("direct system: %u forms, %llu cases, %llu exceptions, %llu no-publication, %llu overflow, %llu table #PF\n",
               forms, (unsigned long long)cases, (unsigned long long)faults,
               (unsigned long long)unpublished, (unsigned long long)overflow_checks, (unsigned long long)table_page_faults);
        return ok && forms == std::size(opcodes) && cases > 5000 && faults > 100 && unpublished > 100 && table_page_faults == 16;
    }

#if defined(__APPLE__) && defined(__aarch64__)
    inline static u32 system_fault_gdt_base{}, system_fault_idt_base{};
    inline static u16 system_fault_gdt_limit{}, system_fault_idt_limit{};
    static bool system_fault(void *opaque, uint64_t address, el1::fault_context &context) {
        auto &cpu = *direct_fault_cpu;
        direct_fault_ok = direct_fault_ok && cpu.regs.GDTR.base == system_fault_gdt_base &&
            cpu.regs.GDTR.limit == system_fault_gdt_limit && cpu.regs.IDTR.base == system_fault_idt_base &&
            cpu.regs.IDTR.limit == system_fault_idt_limit &&
            cpu.executing_cell == direct_fault_cell + 1 && cpu.d.start_IP == 0xBAD00000;
        return direct_fault(opaque, address, context);
    }

    static bool direct_system_raw_faults(core<V> &cpu, u64 &cases) {
        constexpr size_t bytes = 0x10000;
        auto *window = el1_test_memory::anonymous(bytes, PROT_READ | PROT_WRITE);
        auto *old_read = cpu.host_mmu_window, *old_write = cpu.host_mmu_write_window;

        cpu.host_mmu_window = cpu.host_mmu_write_window = window;

        el1_test_memory::push_handler(&system_fault, nullptr);
        struct row {
            u16 code; u8 sub; bool wide, store, deferred_eip;
            typename core<V>::cached_insfunc exec, fallback_exec;
        };
#define SYSTEM_FAULT_ROW(code, sub, wide) row{code,sub,wide, \
    code == 0x63 || (code == 0x101 && (sub < 2 || sub == 4)), false, \
    &core<V>::template cached_system<code,wide,(code != 0xD7),sub,1>, \
    &core<V>::template cached_system<code,wide,(code != 0xD7),sub,0>}
#define SYSTEM_MEMORY_ROW(code, sub, wide) row{code,sub,wide,true,true, \
    &core<V>::template cached_memory<code,wide,sub,1>, &core<V>::template cached_memory<code,wide,sub,0>}
        const row rows[]{SYSTEM_FAULT_ROW(0xF6,6,false),SYSTEM_FAULT_ROW(0xF6,7,false),
            SYSTEM_FAULT_ROW(0xF7,6,false),SYSTEM_FAULT_ROW(0xF7,7,false),
            SYSTEM_FAULT_ROW(0xF7,6,true),SYSTEM_FAULT_ROW(0xF7,7,true),
            SYSTEM_FAULT_ROW(0x62,0,false),SYSTEM_FAULT_ROW(0x62,0,true),
            SYSTEM_FAULT_ROW(0x63,0,false),SYSTEM_FAULT_ROW(0x63,0,true),
            SYSTEM_FAULT_ROW(0x101,0,false),SYSTEM_FAULT_ROW(0x101,1,true),
            SYSTEM_FAULT_ROW(0x101,2,false),SYSTEM_FAULT_ROW(0x101,3,true),
            SYSTEM_FAULT_ROW(0x101,4,false),SYSTEM_FAULT_ROW(0x101,6,true),
            SYSTEM_FAULT_ROW(0xD7,0,false),SYSTEM_FAULT_ROW(0xD7,0,true),
            SYSTEM_MEMORY_ROW(0x01,0,true),SYSTEM_MEMORY_ROW(0xC7,0,true),
            SYSTEM_MEMORY_ROW(0xF7,3,true),SYSTEM_MEMORY_ROW(0x87,0,true)};
#undef SYSTEM_FAULT_ROW
#undef SYSTEM_MEMORY_ROW
        bool ok = true;
        std::array<u8, bytes> initial{}, expected{};
        for (const auto &r : rows) for (bool fallback : {false, true}) {
            if (!ok) continue;
            const auto exec = fallback ? r.fallback_exec : r.exec;
            const bool table = r.code == 0x101 && r.sub < 4;
            const bool store = r.store;
            initial.fill(0);
            const u32 value = r.code == 0x63 ? 0 : 2;
            const u32 off = table ? 0xBFFC : 0xC000;
            memcpy(initial.data() + off, &value, 4);
            if (r.code == 0x62) {
                const u32 upper = 4;
                memcpy(initial.data() + off + (r.wide ? 4 : 2), &upper, 4);
            }
            cpu.extended_mode_key_enabled = cpu.software_mmu_enabled = true;
            cpu.cached_chain_active = cpu.cached_chain_host_mmu = true;
            cpu.cached_chain_force_checked = cpu.rf_pending_clear = false;
            cpu.native_executing = cpu.native_code_write_ci_resume_exit_after_retry = false;
            cpu.virtual_end() = false;
            cpu.regs.F.unpack(2); cpu.regs.EIP = 0x1234; cpu.regs.EAX = 1; cpu.regs.EDX = 0;
            cpu.regs.ECX = 3; cpu.regs.EBX = 0xBFFF;
            if (r.code == 0x62) cpu.regs.EAX = 3;
            cpu.regs.CR0 = 0x80000001;
            cpu.regs.GDTR.base = 0xABCDEF01; cpu.regs.IDTR.base = 0x23456789;
            cpu.regs.GDTR.limit = 0x1357; cpu.regs.IDTR.limit = 0x2468;
            for (auto &seg : cpu.segd) {
                seg.base = 0; seg.limit = 0xFFFFFFFFu; seg.pl = 0;
                seg.db = seg.wr = seg.valid = seg.flat = seg.flat_write = true; seg.ed = false;
            }
            cpu.cycles = 100; cpu.native_mask_refresh();
            typename core<V>::decoded_cell_build build{};
            build.opcode = r.code < 256 ? r.code : 0x0F; build.opcode2 = r.code & 255;
            build.subop = r.sub; build.modrm = r.sub << 3 | 1;
            build.osize32 = r.wide; build.asize32 = build.ea.address32 = true;
            build.has_modrm = build.has_ea = r.code != 0xD7;
            build.ea.is_reg = false; build.ea.base = build.ea.index = 0xFF;
            build.ea.displacement = off; build.ea.default_seg = SEG_DS;
            build.length = 3; build.modeled_cycles = 7;
            build.deferred_eip = r.deferred_eip;
            build.immediate_count = 1; build.immediate0 = 7;
            typename core<V>::decoded_cell cells[2]{};
            cells[0] = build; cells[0].exec = exec; cells[1].exec = &direct_tail_stop;
            const REGS before = cpu.regs;
            memcpy(window, initial.data(), bytes);
            direct_test_entry(cpu, cells);
            const REGS after = cpu.regs;
            memcpy(expected.data(), window, bytes);
            cpu.regs = before; cpu.cycles = 100; cpu.native_mask_refresh();
            memcpy(window, initial.data(), bytes);
            cpu.d.start_IP = 0xBAD00000; cpu.start_regs.EIP = 0xBAD00001;
            cpu.executing_cell = &cells[1];
            direct_fault_cpu = &cpu; direct_fault_cell = cells;
            direct_fault_eip = before.EIP; direct_fault_flags = before.F.pack();
            memcpy(direct_fault_regs.data(), &before.EAX, 32);
            system_fault_gdt_base = before.GDTR.base; system_fault_gdt_limit = before.GDTR.limit;
            system_fault_idt_base = before.IDTR.base; system_fault_idt_limit = before.IDTR.limit;
            direct_fault_count = 0; direct_fault_ok = 1;
            if (el1_test_memory::mprotect(window + 0xC000, getpagesize(), store ? PROT_READ : PROT_NONE)) abort();
            direct_test_entry(cpu, cells);
            if (el1_test_memory::mprotect(window + 0xC000, getpagesize(), PROT_READ | PROT_WRITE)) abort();
            ++cases;
            ok &= direct_fault_count == 1 && direct_fault_ok && cpu.cycles == 107 &&
                cpu.regs.EIP == after.EIP && cpu.regs.F.pack() == after.F.pack() &&
                !memcmp(&cpu.regs.EAX, &after.EAX, 32) && !memcmp(window, expected.data(), bytes) &&
                cpu.regs.GDTR.base == after.GDTR.base && cpu.regs.GDTR.limit == after.GDTR.limit &&
                cpu.regs.IDTR.base == after.IDTR.base && cpu.regs.IDTR.limit == after.IDTR.limit;
            if (!ok) {
                printf("FAIL direct system raw fault op=%03x sub=%u wide=%u fallback=%u count=%d state=%d "
                    "cycles=%llu eip=%x/%x flags=%x/%x gpr=%d mem=%d tables=%x:%x/%x:%x %x:%x/%x:%x\n",
                    r.code, r.sub, r.wide, fallback, int(direct_fault_count), int(direct_fault_ok),
                    (unsigned long long)cpu.cycles, cpu.regs.EIP, after.EIP, cpu.regs.F.pack(), after.F.pack(),
                    memcmp(&cpu.regs.EAX, &after.EAX, 32), memcmp(window, expected.data(), bytes),
                    cpu.regs.GDTR.base,cpu.regs.GDTR.limit,after.GDTR.base,after.GDTR.limit,
                    cpu.regs.IDTR.base,cpu.regs.IDTR.limit,after.IDTR.base,after.IDTR.limit);
                break;
            }
        }
        cpu.executing_cell = nullptr; cpu.cached_chain_active = false;
        cpu.host_mmu_window = old_read; cpu.host_mmu_write_window = old_write;
        el1_test_memory::pop_handler(&system_fault);
        el1_test_memory::munmap(window, bytes);
        printf("direct system raw faults: %llu cases, exact retry %s\n", (unsigned long long)cases, ok ? "correct" : "FAILED");
        return ok && cases == 2 * std::size(rows);
    }
#endif
