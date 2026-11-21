    static bool direct_string_family(core<V> &cpu, core<V> &reference,
                                     u8 *mem, u8 *reference_mem, u64 &cases) {
        constexpr u8 forms[]{0xA4,0xA5,0xA6,0xA7,0xAA,0xAB,0xAC,0xAD,
                             0xAE,0xAF,0x6C,0x6D,0x6E,0x6F};
        constexpr u32 counts[]{0,1,2,3,7,16,17,33};
        constexpr i64 remaining[]{-1,0,1,6,7,8,14,10000};
        const auto old_fast = cpu.fast_ram, ref_fast = reference.fast_ram;
        const auto old_limit = cpu.fast_ram_limit, ref_limit = reference.fast_ram_limit;
        const auto old_in8 = cpu.in8, ref_in8 = reference.in8;
        const auto old_in16 = cpu.in16, ref_in16 = reference.in16;
        const auto old_in32 = cpu.in32, ref_in32 = reference.in32;
        const auto old_out8 = cpu.out8, ref_out8 = reference.out8;
        const auto old_out16 = cpu.out16, ref_out16 = reference.out16;
        const auto old_out32 = cpu.out32, ref_out32 = reference.out32;
        typename core<V>::decoded_block owner{}, old_owner{};
        owner.cells.resize(3); old_owner.cells.resize(3);
        bool ok = true;
        u64 faults = 0, budgets = 0, unpublished = 0;
        for (u8 op : forms) for (bool wide : {false,true})
        for (bool address32 : {false,true}) for (u8 rep : {u8(0),u8(0xF2),u8(0xF3)})
        for (bool backwards : {false,true}) for (u8 mode = 0; mode < 9; ++mode)
        for (u32 trial = 0; trial < std::size(counts); ++trial) {
            if (!ok) continue;
            if (!(op & 1) && wide) continue;
            const u32 width = !(op & 1) ? 1 : wide ? 4 : 2;
            const bool raw = mode == 0 || mode == 8, bus = mode == 3;
            const u32 pl = raw ? 3 : 0;
            const bool source = (op & 0xFE) == 0xA4 || (op & 0xFE) == 0xA6 ||
                                (op & 0xFE) == 0xAC || (op & 0xFE) == 0x6E;
            const bool io = op < 0x70;
            const u32 src = trial == 6 ? 0xFFFF : trial & 1 ? 0x8FFD : 0x8080;
            const u32 dst = trial == 5 ? src + 1 : trial & 1 ? 0xAFFD : 0xA080;
            memset(mem, 0, 0x10000);
            for (u32 n = 0x8000; n < 0x10000; ++n)
                mem[n] = trial & 2 ? u8(n * 13 + (n >> 4)) : u8(0x45);
            const u8 code_desc[]{0xFF,0xFF,0,0,0,0x9B,0xCF,0};
            const u8 data_desc[]{0xFF,0xFF,0,0,0,0x93,0xCF,0};
            memcpy(mem + 0x2008,code_desc,8); memcpy(mem + 0x2010,data_desc,8);
            for (u32 vector = 0; vector < 32; ++vector) {
                const u32 target = 0x4000 + vector * 32;
                const u8 gate[]{u8(target),u8(target >> 8),8,0,0,0x8E,0,0};
                memcpy(mem + 0x3000 + vector * 8,gate,8);
            }
            // Fault after the last complete iteration on either side of a page.
            for (u32 page : {8u,9u,10u,11u,15u,16u}) {
                // The decoded ED oracle still walks a crossing operand. Give
                // both pages an established A bit for those cases; in-page ED
                // cases retain cleared A to prove raw accesses do not rewalk.
                const auto crosses_page = [&](u32 start) {
                    for (u32 n = 0; n < (rep ? counts[trial] : 1); ++n) {
                        const u32 off = address32 ? start : u16(start);
                        if ((off & 4095u) + width > 4096u &&
                            (page == off / 4096 || page == (off + width - 1) / 4096)) return true;
                        start += backwards ? -width : width;
                    }
                    return false;
                };
                const bool crossing = crosses_page(dst) || (source && crosses_page(src));
                const u32 pte = (page << 12) | ((mode == 4 && page == 9) ||
                    (mode == 5 && page == 11) ? 0 : mode == 8 && !crossing ? 0x47 : 0x67);
                memcpy(mem + 0x11000 + page * 4,&pte,4);
                memcpy(reference_mem + 0x11000 + page * 4,&pte,4);
            }
            memcpy(reference_mem,mem,0x10000);
            u64 master = 1000, old_master = 1000;
            const u32 settled = trial & 1 ? 3 : 0;
            const i64 event = 1000 + 11 - settled + remaining[trial];
            for (auto *c : {&cpu,&reference}) {
                const bool current = c == &cpu;
                c->software_mmu_enabled = true;
                c->extended_mode_key_enabled = raw;
                c->set_fast_ram(bus ? nullptr : current ? old_fast : ref_fast,
                                bus ? 0 : current ? old_limit : ref_limit);
                c->regs = REGS{};
                c->regs.CR0 = 0x80000001; c->regs.CR3 = 0x10000;
                c->regs.EIP = 0x1234; c->regs.ESP = 0x7000;
                c->regs.CS = 8 | pl;
                c->regs.DS = c->regs.ES = c->regs.SS = c->regs.FS = c->regs.GS = 16 | pl;
                c->regs.GDTR.base = 0x2000; c->regs.GDTR.limit = 0x17;
                c->regs.IDTR.base = 0x3000; c->regs.IDTR.limit = 0x7FF;
                c->regs.F.unpack(2 | ((trial * 0x9B) & 0xCD5));
                c->regs.F.DF = backwards; c->regs.F.IOPL = 3;
                c->regs.EAX = 0x45454545; c->regs.EDX = 0x123;
                c->regs.ESI = src; c->regs.EDI = dst; c->regs.ECX = counts[trial];
                if (!address32) {
                    c->regs.ESI |= 0x12340000; c->regs.EDI |= 0xABCD0000; c->regs.ECX |= 0xBEEF0000;
                }
                for (auto &seg : c->segd) {
                    seg.base = 0; seg.limit = 0xFFFFFFFFu; seg.pl = pl;
                    seg.db = seg.wr = seg.valid = seg.flat = seg.flat_write = true; seg.ed = false;
                }
                c->segd[SEG_CS].db = address32;
                if (mode == 2) {
                    c->segd[SEG_DS].base = c->segd[SEG_FS].base = 0x100;
                    c->segd[SEG_ES].base = 0x200;
                    for (u32 s : {u32(SEG_DS),u32(SEG_FS),u32(SEG_ES)})
                        c->segd[s].flat = c->segd[s].flat_write = false;
                }
                if (mode == 8) {
                    // Win9x's base-zero expand-down data segments still use the
                    // same raw RAM projections after their lower-bound check.
                    for (u32 s : {u32(SEG_DS),u32(SEG_FS),u32(SEG_ES)}) {
                        c->segd[s].ed = true; c->segd[s].limit = 0x7FFF;
                        c->segd[s].flat = c->segd[s].flat_write = false;
                    }
                }
                if (mode == 6 || mode == 7) {
                    const u32 s = mode == 6 && source ? (trial & 1 ? SEG_FS : SEG_DS) : SEG_ES;
                    c->segd[s].limit = mode == 6 && source ? src + width - 1 : dst + width - 1;
                    c->segd[s].flat = c->segd[s].flat_write = false;
                }
                c->cached_chain_active = true; c->cached_chain_host_mmu = raw;
                c->cached_chain_force_checked = !raw;
                c->cached_chain_master_cycles = current ? &master : &old_master;
                c->rep_master_cycles = c->cached_chain_master_cycles;
                c->rep_next_event = trial == 7 ? nullptr : &event;
                c->rep_fallback_deadline = 100000;
                c->active_cached_block = current ? &owner : &old_owner;
                c->cached_chain_settled_cycles = settled;
#if defined(PC_CI_RUNTIME_PROFILES) || (defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG)
                c->cached_chain_settled_cells = 0;
                c->cached_chain_retired = 0;
#endif
                c->rf_pending_clear = c->interrupt_inhibit = c->halted = c->shutdown = false;
                c->guest_reset_pending = c->native_executing = c->native_code_write_ci_resume_exit_after_retry = false;
                c->virtual_end() = false; c->last_exception_type = core<V>::ET_BENIGN;
                c->d.delivering = false; c->cycles = 100;
                c->string_batch_enabled = trial & 1;
                c->in8 = &system_in8; c->in16 = &system_in16; c->in32 = &system_in32;
                c->out8 = &system_out8; c->out16 = &system_out16; c->out32 = &system_out32;
                for (u32 page : {8u,9u,10u,11u,15u,16u}) c->invalidate_tlb(page << 12);
                c->native_mask_refresh();
            }
            typename core<V>::decoded_cell_build build{};
            build.force_checked = !raw;
            build.opcode = op; build.osize32 = wide; build.asize32 = address32;
            build.rep = rep; build.seg_override = trial & 1 ? SEG_FS : -1;
            build.length = 4;
            reference.d.opcode = op; reference.d.rep = rep;
            reference.d.osize32 = wide; reference.d.asize32 = address32;
            build.modeled_cycles = reference.modeled_instruction_cycles(io ? 8 : 17);
            const auto selected = cpu.resolve_string_exec(build);
            if (!selected || cpu.resolve_cell_exec(build) != selected) {
                printf("FAIL direct string selection %02x\n",op); ok = false; break;
            }
            auto *cells = owner.cells.data(), *old_cells = old_owner.cells.data();
            cells[0].modeled_cycles = old_cells[0].modeled_cycles = 11;
            cells[1] = old_cells[1] = build;
            cells[1].exec = selected; old_cells[1].exec = reference.resolve_generic_cell_exec(build);
            cells[2].exec = old_cells[2].exec = &direct_tail_stop;
            cpu.d.start_IP = 0xBAD00000; cpu.start_regs.EIP = 0xBAD00001;
            cpu.executing_cell = cells + 2; cpu.immediate_index = 99;
            std::array<u8,sizeof(cpu.d)> saved{}; memcpy(saved.data(),&cpu.d,sizeof(cpu.d));
            system_io_cpu = &reference; system_io_digest = 0;
            const bool old_fault = direct_system_execute(reference,old_cells + 1);
            const u64 old_io = system_io_digest;
            system_io_cpu = &cpu; system_io_digest = 0;
            const bool new_fault = direct_system_execute(cpu,cells + 1);
            ++cases; faults += new_fault; budgets += cpu.virtual_end();
            ok = new_fault == old_fault && segment_regs_equal(cpu.regs,reference.regs) &&
                cpu.cycles == reference.cycles && master == old_master &&
                cpu.virtual_end() == reference.virtual_end() &&
#if defined(PC_CI_RUNTIME_PROFILES) || (defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG)
                cpu.cached_chain_retired == reference.cached_chain_retired &&
#endif
                cpu.cached_chain_settled_cycles == reference.cached_chain_settled_cycles &&
                system_io_digest == old_io && !memcmp(mem,reference_mem,0x10000);
            if (mode == 8) {
                // Clearing A without invalidating an established raw mapping
                // must not start a fresh checked walk just because this is ED.
                ok &= !memcmp(mem + 0x11000,reference_mem + 0x11000,0x1000);
            }
            if (raw && !io && !new_fault && !cpu.virtual_end() &&
                !(trial & 1) && trial != 6) {
                ++unpublished;
                ok &= cpu.executing_cell == cells + 2 && cpu.immediate_index == 99 &&
                    !memcmp(saved.data(),&cpu.d,sizeof(cpu.d));
            }
            if (!ok) printf("FAIL direct string op=%02x wide=%u a32=%u rep=%02x df=%u mode=%u trial=%u "
                "fault=%u/%u eip=%x/%x cx=%x/%x si=%x/%x di=%x/%x cyc=%llu/%llu master=%llu/%llu "
                "flags=%x/%x io=%llx/%llx\n",op,wide,address32,rep,backwards,mode,trial,
                new_fault,old_fault,cpu.regs.EIP,reference.regs.EIP,cpu.regs.ECX,reference.regs.ECX,
                cpu.regs.ESI,reference.regs.ESI,cpu.regs.EDI,reference.regs.EDI,
                (unsigned long long)cpu.cycles,(unsigned long long)reference.cycles,
                (unsigned long long)master,(unsigned long long)old_master,cpu.regs.F.pack(),reference.regs.F.pack(),
                (unsigned long long)system_io_digest,(unsigned long long)old_io);
        }
        cpu.set_fast_ram(old_fast,old_limit); reference.set_fast_ram(ref_fast,ref_limit);
        cpu.in8 = old_in8; cpu.in16 = old_in16; cpu.in32 = old_in32;
        cpu.out8 = old_out8; cpu.out16 = old_out16; cpu.out32 = old_out32;
        reference.in8 = ref_in8; reference.in16 = ref_in16; reference.in32 = ref_in32;
        reference.out8 = ref_out8; reference.out16 = ref_out16; reference.out32 = ref_out32;
        for (auto *c : {&cpu,&reference}) {
            c->active_cached_block = nullptr; c->executing_cell = nullptr;
            c->cached_chain_master_cycles = c->rep_master_cycles = nullptr; c->rep_next_event = nullptr;
            c->cached_chain_active = false;
        }
        printf("direct string: %llu cases, %llu exceptions, %llu budget exits, %llu no-publication\n",
            (unsigned long long)cases,(unsigned long long)faults,(unsigned long long)budgets,(unsigned long long)unpublished);
        return ok && cases > 10000 && faults > 100 && budgets > 100 && unpublished > 100;
    }

    static bool direct_string_decoded_io_timing(core<V> &cpu, u8 *mem, u64 &cases) {
        // Decode actual bytes: constructing a test cell with modeled_cycles(8)
        // concealed the decoder's modeled_cycles(0) fallback for REP INS/OUTS.
        bool ok = true;
        const auto old_in8 = cpu.in8; const auto old_in16 = cpu.in16; const auto old_in32 = cpu.in32;
        const auto old_out8 = cpu.out8; const auto old_out16 = cpu.out16; const auto old_out32 = cpu.out32;
        for (bool input : {false,true}) for (u32 width : {1u,2u,4u})
        for (bool address32 : {false,true}) for (u8 rep : {u8(0xF2),u8(0xF3)})
        for (u32 count : {0u,1u,2u,256u}) for (i64 remaining : {-1,8,63})
        for (bool direct : {false,true}) {
            cpu.regs = REGS{}; cpu.regs.CR0 = 0x80000001; cpu.regs.CR3 = 0x10000;
            cpu.regs.EIP = 0x100; cpu.regs.ECX = count;
            cpu.regs.ESI = 0x8000; cpu.regs.EDI = 0xA000; cpu.regs.EDX = 0x1F0;
            cpu.regs.F.IOPL = 3;
            for (auto &seg : cpu.segd) seg = {0,0xFFFFFFFFu,true};
            cpu.segd[SEG_CS].db = true;
            u32 length = 0; mem[0x100 + length++] = rep;
            if (width == 2) mem[0x100 + length++] = 0x66;
            if (!address32) mem[0x100 + length++] = 0x67;
            mem[0x100 + length++] = (input ? 0x6C : 0x6E) | (width != 1);
            typename core<V>::decoded_cell_build build{};
            std::array<u32,15> physical{}; std::array<u8,15> bytes{};
            const bool decoded = cpu.decode_cached_instruction(0x100,build,0,0,physical,bytes,false);
            typename core<V>::decoded_block owner{}; owner.cells.resize(2);
            owner.cells[0] = build;
            owner.cells[0].exec = direct ? cpu.resolve_string_exec(build) : cpu.resolve_generic_cell_exec(build);
            owner.cells[1].exec = &direct_tail_stop;
            cpu.active_cached_block = &owner;
            cpu.cached_chain_active = true; cpu.cached_chain_host_mmu = false;
            cpu.cached_chain_force_checked = false; cpu.native_executing = false;
            cpu.native_code_write_ci_resume_exit_after_retry = false;
            cpu.cached_chain_settled_cycles = 0;
#if defined(PC_CI_RUNTIME_PROFILES) || (defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG)
            cpu.cached_chain_settled_cells = 0;
#endif
            cpu.cycles = 100; u64 master = 1000;
            const i64 deadline = remaining < 0 ? -1 : 1000 + remaining;
            cpu.cached_chain_master_cycles = cpu.rep_master_cycles = &master;
            cpu.rep_next_event = &deadline; cpu.rep_fallback_deadline = 100000;
            cpu.virtual_end() = false;
            cpu.in8 = &system_in8; cpu.in16 = &system_in16; cpu.in32 = &system_in32;
            cpu.out8 = &system_out8; cpu.out16 = &system_out16; cpu.out32 = &system_out32;
            system_io_cpu = &cpu; system_io_digest = 0;
            if (decoded && owner.cells[0].exec) direct_test_entry(cpu,owner.cells.data());
            cpu.end_ci_clock();
            const u32 iterations = remaining < 0 ? count :
                std::min(count,static_cast<u32>((remaining + 7) / 8));
            const u32 expected = 8 * std::max(1u,iterations);
            const u32 expected_eip = iterations == count ? 0x100 + length : 0x100;
            const bool pass = decoded && build.length == length && build.modeled_cycles == 8 &&
                cpu.cycles == 100 + expected && cpu.regs.ECX == count - iterations &&
                cpu.regs.EIP == expected_eip;
            ++cases; ok &= pass;
            if (!pass && cases < 12) printf("FAIL decoded REP I/O in=%u width=%u a32=%u rep=%02x "
                "direct=%u count=%u remaining=%lld baked=%u cycles=%llu/%u cx=%u/%u "
                "eip=%08x/%08x\n",
                input,width,address32,rep,direct,count,static_cast<long long>(remaining),
                build.modeled_cycles,static_cast<unsigned long long>(cpu.cycles),100 + expected,
                cpu.regs.ECX,count - iterations,cpu.regs.EIP,expected_eip);
            cpu.active_cached_block = nullptr;
        }
        cpu.cached_chain_active = false; cpu.cached_chain_master_cycles = cpu.rep_master_cycles = nullptr;
        cpu.rep_next_event = nullptr; cpu.executing_cell = nullptr;
        cpu.in8 = old_in8; cpu.in16 = old_in16; cpu.in32 = old_in32;
        cpu.out8 = old_out8; cpu.out16 = old_out16; cpu.out32 = old_out32;
        return ok && cases == 576;
    }

#if defined(__APPLE__) && defined(__aarch64__)
    inline static jmp_buf ins_probe_escape;
    inline static u32 ins_probe_reads{};
    static u8 ins_probe_in8(void *, u16) { return u8(++ins_probe_reads); }
    static u16 ins_probe_in16(void *, u16) { return u16(++ins_probe_reads); }
    static u32 ins_probe_in32(void *, u16) { return ++ins_probe_reads; }

    static bool ins_probe(void *opaque, uint64_t address, el1::fault_context &context) {
        // A raw mapping/code-page bailout after IN would replay an irreversible
        // device read. Catch that unsafe access rather than letting this test
        // crash or silently repair the alias and conceal the missing preflight.
        longjmp(ins_probe_escape, 1);
    }

    static bool direct_ins_preflight(core<V> &cpu, u8 *mem, u64 &cases) {
        constexpr u32 bytes = 0x20000, destination = 0xA080;
        auto *window = el1_test_memory::anonymous(bytes, PROT_NONE);
        auto *const old_read = cpu.host_mmu_window, *const old_write = cpu.host_mmu_write_window;

        const auto old_in8 = cpu.in8; const auto old_in16 = cpu.in16; const auto old_in32 = cpu.in32;
        el1_test_memory::push_handler(&ins_probe, nullptr);
        bool ok = true;
        for (u32 width : {1u,2u,4u}) for (bool address32 : {false,true})
        for (bool rep : {false,true}) for (bool nonflat : {false,true})
        for (bool direct : {false,true}) {
            const u32 count = rep ? 256 : 1;
            memset(mem + destination,0xA5,1024);
            cpu.regs = REGS{}; cpu.regs.CR0 = 0x80000001; cpu.regs.CR3 = 0x10000;
            cpu.regs.EIP = 0x1234; cpu.regs.EDI = destination - (nonflat ? 0x100 : 0);
            cpu.regs.ECX = count; cpu.regs.EDX = 0x1F0; cpu.regs.F.IOPL = 3;
            for (auto &seg : cpu.segd) seg = {0,0xFFFFFFFFu,true};
            cpu.segd[SEG_CS].db = address32;
            cpu.segd[SEG_ES].base = nonflat ? 0x100 : 0;
            cpu.host_mmu_window = cpu.host_mmu_write_window = window;

            cpu.cached_chain_active = cpu.cached_chain_host_mmu = true;
            cpu.cached_chain_force_checked = false;
            cpu.rep_master_cycles = nullptr; cpu.rep_next_event = nullptr;
            cpu.native_executing = cpu.native_code_write_ci_resume_exit_after_retry = false;
            cpu.cycles = 100; u64 master = 1000; cpu.cached_chain_master_cycles = &master;
            cpu.virtual_end() = false; cpu.in8 = &ins_probe_in8;
            cpu.in16 = &ins_probe_in16; cpu.in32 = &ins_probe_in32;
            typename core<V>::decoded_block owner{};
            owner.cells.resize(2); cpu.active_cached_block = &owner;
            typename core<V>::decoded_cell_build build{};
            build.opcode = width == 1 ? 0x6C : 0x6D; build.osize32 = width == 4;
            build.asize32 = address32; build.rep = rep ? 0xF3 : 0;
            build.length = 2; build.modeled_cycles = 8;
            owner.cells[0] = build;
            owner.cells[0].exec = direct ? cpu.resolve_string_exec(build) :
                                         cpu.resolve_generic_cell_exec(build);
            owner.cells[1].exec = &direct_tail_stop;
            ins_probe_reads = 0;
            const bool raw_fault = setjmp(ins_probe_escape) != 0;
            if (!raw_fault) direct_test_entry(cpu,owner.cells.data());
            bool pass = !raw_fault && ins_probe_reads == count;
            for (u32 n = 0; n < count; ++n) {
                u32 actual = 0; memcpy(&actual,mem + destination + n * width,width);
                pass &= actual == (width == 1 ? u8(n + 1) : n + 1);
            }
            ++cases; ok &= pass;
            if (!pass) printf("FAIL INS destination preflight direct=%u width=%u a32=%u rep=%u nonflat=%u "
                              "raw-fault=%u port-reads=%u/%u\n",
                              direct,width,address32,rep,nonflat,raw_fault,ins_probe_reads,count);
            cpu.end_ci_clock(); cpu.active_cached_block = nullptr;
        }
        el1_test_memory::pop_handler(&ins_probe);
        cpu.host_mmu_window = old_read; cpu.host_mmu_write_window = old_write;

        cpu.in8 = old_in8; cpu.in16 = old_in16; cpu.in32 = old_in32;
        cpu.cached_chain_active = false; cpu.cached_chain_master_cycles = nullptr;
        cpu.executing_cell = nullptr; el1_test_memory::munmap(window,bytes);
        return ok && cases == 48;
    }

    inline static u32 string_fault_elapsed{};
    inline static bool string_fault_generic{};
    static bool string_fault(void *opaque, uint64_t address, el1::fault_context &context) {
                u64 gprs[31];
        memcpy(gprs, context.gpr.data(), sizeof gprs);
        ci_fault::identity recovered{};
        const u64 pc = context.pc;
        auto &cpu = *direct_fault_cpu;
        direct_fault_ok = direct_fault_ok && ci_fault::lookup(pc,gprs,recovered) &&
            recovered.dynamic_cycles && recovered.cycles == string_fault_elapsed &&
            cpu.cycles == 100 &&
            cpu.executing_cell == direct_fault_cell + (string_fault_generic ? 0 : 1) &&
            cpu.d.start_IP == (string_fault_generic ? direct_fault_eip : 0xBAD00000);
        direct_fault(opaque, address, context); // production publication + exact-PC repair
        direct_fault_ok = direct_fault_ok && cpu.d.string_op && cpu.d.cyc == string_fault_elapsed &&
            context.pc == pc;
        return true;
    }

    static bool direct_string_raw_faults(core<V> &cpu, u64 &cases) {
        constexpr size_t bytes = 0x20000;
        auto *window = el1_test_memory::anonymous(bytes, PROT_READ|PROT_WRITE);
        auto *old_read = cpu.host_mmu_window, *old_write = cpu.host_mmu_write_window;

        cpu.host_mmu_window = cpu.host_mmu_write_window = window;
        el1_test_memory::push_handler(&string_fault, nullptr);
        bool ok = true;
        std::array<u8,bytes> expected{};
        for (u8 op : {u8(0xA4),u8(0xA5),u8(0xAA),u8(0xAB),u8(0xAC),u8(0xAD)})
        for (bool wide : {false,true}) for (bool address32 : {false,true})
        for (u8 rep : {u8(0xF2),u8(0xF3)}) for (bool backwards : {false,true})
        for (bool batching : {false,true}) for (bool unguarded : {false,true})
        for (bool destination_fault : {false,true}) for (bool generic : {false,true})
        for (bool exact_boundary : {false,true}) {
            if (!ok) continue;
            if (!(op & 1) && wide) continue;
            if (destination_fault && (op & 0xFE) != 0xA4) continue;
            // Generic REP batching resolves physical RAM before touching the
            // protected host aperture. Its scalar form is the path whose
            // fault recovery must retain live iteration cycles.
            if (generic && batching) continue;
            // Direct leaves already canonicalize both EIP outcomes themselves. The second
            // generic pass combines a raw exact-PC retry with completion on the scheduler
            // deadline: fault reconstruction has restored the REP start, so the budget exit
            // must explicitly publish the sequential PC when CX reaches zero.
            if (exact_boundary && !generic) continue;
            const u32 width = !(op & 1) ? 1 : wide ? 4 : 2;
            const bool source = (op & 0xFE) != 0xAA, destination = (op & 0xFE) != 0xAC;
            const i32 delta = backwards ? -i32(width) : i32(width);
            const u32 crossing = backwards ? 0xC000 + 3 * width : 0xC000 - 4 * width;
            const u32 src = source && !destination_fault ? crossing : 0x5000;
            const u32 dst = source && !destination_fault ? 0x5000 : crossing;
            u64 master = 1000;
            cpu.cached_chain_active = cpu.cached_chain_host_mmu = true;
            cpu.extended_mode_key_enabled = !unguarded;
            cpu.software_mmu_enabled = true;
            cpu.cached_chain_force_checked = cpu.rf_pending_clear = cpu.native_executing = false;
            cpu.native_code_write_ci_resume_exit_after_retry = false;
            const i64 deadline = 1012;
            cpu.rep_master_cycles = exact_boundary ? &master : nullptr;
            cpu.rep_next_event = exact_boundary ? &deadline : nullptr;
            cpu.cached_chain_master_cycles = &master;
            cpu.virtual_end() = false; cpu.string_batch_enabled = batching;
            cpu.regs = REGS{}; cpu.regs.CR0 = 0x80000001; cpu.regs.EIP = 0x1234;
            cpu.regs.CS = 0x1B; cpu.regs.DS = cpu.regs.ES = cpu.regs.SS = 0x23;
            cpu.regs.F.unpack(2); cpu.regs.F.DF = backwards;
            cpu.regs.EAX = 0x45454545; cpu.regs.ECX = 12; cpu.regs.ESI = src; cpu.regs.EDI = dst;
            if (!address32) {
                cpu.regs.ECX |= 0xBEEF0000; cpu.regs.ESI |= 0x12340000; cpu.regs.EDI |= 0xABCD0000;
            }
            for (auto &seg : cpu.segd) {
                seg.base = 0; seg.limit = 0xFFFFFFFFu; seg.pl = 3;
                seg.db = seg.wr = seg.valid = seg.flat = seg.flat_write = true; seg.ed = false;
            }
            cpu.cycles = 100; cpu.native_mask_refresh();
            typename core<V>::decoded_cell_build build{};
            build.opcode = op; build.osize32 = wide; build.asize32 = address32;
            build.rep = rep; build.length = 2; build.modeled_cycles = 1;
            typename core<V>::decoded_block owner{};
            owner.cells.resize(2); owner.instruction_count = 1;
            auto *cells = owner.cells.data();
            cells[0] = build;
            cells[0].exec = generic ? cpu.resolve_generic_cell_exec(build) :
                                      cpu.resolve_string_exec(build);
            // Production construction marks generic strings as deferred-EIP so the common
            // terminal repairs the sequential PC after an exact host-fault reconstruction.
            cells[0].deferred_eip = generic;
            cells[1].exec = &direct_tail_stop;
            cpu.active_cached_block = &owner;
            const REGS before = cpu.regs;
            const auto reset_memory = [&] {
                memset(window,0xCC,bytes); memset(window + 0x8000,0x45,0x8000);
                if (!source) memset(window + 0x8000,0xCC,0x8000);
            };
            reset_memory(); direct_test_entry(cpu,cells);
            const REGS after = cpu.regs;
            const u64 after_cycles = cpu.cycles, after_master = master;
            const bool after_boundary = cpu.virtual_end();
            memcpy(expected.data(),window,bytes);
            cpu.regs = before; cpu.cycles = 100; master = 1000;
            cpu.virtual_end() = false;
#if defined(PC_CI_RUNTIME_PROFILES) || (defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG)
            cpu.cached_chain_settled_cells = 0; cpu.cached_chain_retired = 0;
#endif
            reset_memory();
            cpu.d.start_IP = 0xBAD00000; cpu.start_regs.EIP = 0xBAD00001;
            cpu.executing_cell = cells + 1;
            direct_fault_cpu = &cpu; direct_fault_cell = cells;
            direct_fault_eip = before.EIP; direct_fault_flags = before.F.pack();
            memcpy(direct_fault_regs.data(),&before.EAX,32);
            direct_fault_regs[1] -= 4;
            if (source) direct_fault_regs[6] += 4 * delta;
            if (destination) direct_fault_regs[7] += 4 * delta;
            string_fault_elapsed = 4;
            string_fault_generic = generic;
            direct_fault_count = 0; direct_fault_ok = 1;
            const u32 fault_page = backwards ? 0x8000 : 0xC000;
            if (el1_test_memory::mprotect(window + fault_page,getpagesize(),
                         source && !destination_fault ? PROT_NONE : PROT_READ)) abort();
            direct_test_entry(cpu,cells);
            if (el1_test_memory::mprotect(window + fault_page,getpagesize(),PROT_READ|PROT_WRITE)) abort();
            ++cases;
            ok &= direct_fault_count == 1 && direct_fault_ok && cpu.cycles == after_cycles &&
                master == after_master && cpu.virtual_end() == after_boundary &&
                segment_regs_equal(cpu.regs,after) && !memcmp(window,expected.data(),bytes) &&
                after.ECX == (address32 ? 0 : 0xBEEF0000) && after.EIP == before.EIP + 2 &&
                after.ESI == before.ESI + (source ? 12 * delta : 0) &&
                after.EDI == before.EDI + (destination ? 12 * delta : 0);
            if (!ok) printf("FAIL REP raw generic=%u op=%02x wide=%u a32=%u rep=%02x df=%u batch=%u unguarded=%u "
                "faults=%d state=%d cycles=%llu master=%llu eip=%08x/%08x cx=%08x/%08x "
                "si=%08x/%08x di=%08x/%08x mem=%u exact=%u boundary=%u/%u\n",
                generic,op,wide,address32,rep,backwards,batching,unguarded,
                direct_fault_count,direct_fault_ok,(unsigned long long)cpu.cycles,(unsigned long long)master,
                cpu.regs.EIP,after.EIP,cpu.regs.ECX,after.ECX,cpu.regs.ESI,after.ESI,
                cpu.regs.EDI,after.EDI,!memcmp(window,expected.data(),bytes),exact_boundary,
                cpu.virtual_end(),after_boundary);
        }
        el1_test_memory::pop_handler(&string_fault);
        cpu.host_mmu_window = old_read; cpu.host_mmu_write_window = old_write;
        cpu.cached_chain_master_cycles = nullptr; cpu.executing_cell = nullptr;
        cpu.cached_chain_active = false;
        el1_test_memory::munmap(window,bytes);
        printf("string raw: %llu direct/generic exact-PC retries with completed REP cycles\n",
               (unsigned long long)cases);
        return ok && cases == 768;
    }
#endif
