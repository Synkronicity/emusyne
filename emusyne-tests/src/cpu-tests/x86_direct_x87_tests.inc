    static bool x87_bank_equal(core<V> &a, core<V> &b) {
        bool ok = a.fpu.cw == b.fpu.cw && a.fpu.sw == b.fpu.sw && a.fpu.top == b.fpu.top &&
            a.fpu.opcode == b.fpu.opcode && a.fpu.ins_sel == b.fpu.ins_sel &&
            a.fpu.ins_off == b.fpu.ins_off && a.fpu.data_sel == b.fpu.data_sel &&
            a.fpu.data_off == b.fpu.data_off && a.fpu.native_wide_mask == b.fpu.native_wide_mask &&
            a.fpu.mmx_raw_mask == b.fpu.mmx_raw_mask;
        for (u32 n = 0; n < 8; ++n) {
            const auto x = a.fpu.raw(n), y = b.fpu.raw(n);
            ok &= x.low == y.low && x.high == y.high && a.fpu.tag[n] == b.fpu.tag[n];
        }
        return ok;
    }

    static void x87_fixture(core<V> &c, bool raw, u32 precision, u32 note, u32 trial) {
        far_fixture(c, 1, raw, true, true);
        c.cached_chain_force_checked = !raw;
        c.regs.CR0 |= 0x20; // report #MF internally
        c.fpu.init(); c.fpu.set_mode(2);
        c.fpu.set_native_precision(precision);
        c.x87_note_publication = note;
        c.fpu.set_cw(trial == 1 ? 0x027F : trial == 2 ? 0x007F : 0x037F);
        for (u32 n = 0; n < 8; ++n) c.fpu.set(n, c.fpu.from_i32(n + 1));
        if (trial == 1) { c.fpu.release(0); c.fpu.release(3); } // payloads remain observable
        if (trial == 2) c.fpu.set(0, c.fpu.from_f64_note(0x4330000080000000ull), true);
        c.fpu.top = (trial * 3) & 7;
        c.fpu.ins_off = 0x12345678; c.fpu.data_off = 0x87654321;
        c.fpu.ins_sel = 0x1B; c.fpu.data_sel = 0x23; c.fpu.opcode = 0x123;
        if (trial == 3) c.regs.CR0 |= 8; // #NM before the ten-cycle/access phase
        if (trial == 4) { c.fpu.set_cw(0x037E); c.fpu.raise(X87::SW_IE); }
        c.native_mask_refresh();
    }

    static void x87_memory_fixture(u8 *mem) {
        memset(mem, 0, 0xC000);
        const u8 code_desc[]{0xFF,0xFF,0,0,0,0xFB,0xCF,0};
        const u8 data_desc[]{0xFF,0xFF,0,0,0,0xF3,0xCF,0};
        memcpy(mem + 0x2008, code_desc, 8); memcpy(mem + 0x2010, data_desc, 8);
        for (u32 v = 0; v < 32; ++v) {
            const u32 handler = 0x4000 + v * 32;
            const u8 gate[]{u8(handler),u8(handler >> 8),11,0,0,0xEE,0,0};
            memcpy(mem + 0x3000 + v * 8, gate, 8);
        }
        // A valid environment in both widths, with recognizable saved payloads.
        for (u32 n = 0; n < 128; ++n) mem[0x8000+n] = u8(n*13+7);
        const u32 cw = 0x037F, sw = 0, tags = 0xFFFF;
        memcpy(mem+0x8000,&cw,4); memcpy(mem+0x8004,&sw,4); memcpy(mem+0x8008,&tags,4);
    }

    static bool direct_x87_family(core<V> &cpu, core<V> &reference,
                                  u8 *mem, u8 *reference_mem, u64 &cases) {
        bool ok = true; u64 faults = 0, unpublished = 0;
        for (u32 op = 0xD8; op <= 0xDF; ++op) for (u32 shape = 0; shape < 72; ++shape)
        for (u32 precision : {X87::core::NATIVE_FP32, X87::core::NATIVE_FP64, X87::core::NATIVE_MIXED})
        for (u32 note : {X87::core::NOTE_NONE, X87::core::NOTE_PACKED})
        for (u32 trial = 0; trial < 7; ++trial) for (u32 mode = 0; mode < 3; ++mode) {
            if (!ok) continue;
            const bool raw = mode != 0;
            x87_memory_fixture(mem);
            const u32 operand = trial == 5 ? 0x8FFF : 0x8000;
            if (operand != 0x8000) memcpy(mem + operand, mem + 0x8000, 128);
            memcpy(reference_mem, mem, 0xC000);
            x87_fixture(cpu,raw,precision,note,trial);
            x87_fixture(reference,raw,precision,note,trial);
            if (mode == 2) for (auto *c : {&cpu,&reference}) {
                c->segd[SEG_DS].ed = true;
                c->segd[SEG_DS].limit = 0x7FFF;
                c->segd[SEG_DS].flat = c->segd[SEG_DS].flat_write = false;
                c->native_mask_refresh();
            }
            if (trial == 6) for (auto *c : {&cpu,&reference}) {
                c->segd[SEG_DS].limit = operand + 3;
                c->segd[SEG_DS].flat = c->segd[SEG_DS].flat_write = false;
                c->native_mask_refresh();
            }
            typename core<V>::decoded_cell_build build{};
            build.force_checked = !raw;
            build.opcode = op; build.osize32 = trial & 1;
            build.asize32 = build.ea.address32 = trial & 2;
            build.modrm = shape < 8 ? (shape << 3) | 5 : 0xC0 + shape - 8;
            build.subop = (build.modrm >> 3) & 7;
            build.ea.is_reg = shape >= 8; build.has_modrm = build.has_ea = true;
            build.ea.base = build.ea.index = 0xFF; build.ea.default_seg = SEG_DS;
            build.ea.displacement = operand; build.length = 6; build.modeled_cycles = 4;
            const auto selected = cpu.resolve_cell_exec(build);
            typename core<V>::decoded_cell cells[2]{}, old_cells[2]{};
            cells[0] = old_cells[0] = build; cells[0].exec = selected;
            old_cells[0].exec = reference.resolve_generic_cell_exec(build);
            cells[1].exec = old_cells[1].exec = &direct_tail_stop;
            const bool accessed_case = mode == 2 && op == 0xD8 && shape == 2 &&
                trial == 0 && precision == X87::core::NATIVE_FP32 &&
                note == X87::core::NOTE_NONE;
            constexpr u32 pte_address = 0x11000 + 8 * 4;
            if (accessed_case) {
                // FCOM m32 uses an already-mapped ED operand, with A cleared
                // and the cold software owner evicted. Neither core may walk
                // again merely because it selected a different x87 leaf.
                const u32 pte = 0x8047;
                memcpy(mem + pte_address, &pte, sizeof pte);
                memcpy(reference_mem + pte_address, &pte, sizeof pte);
                cpu.tlb[8] = {}; reference.tlb[8] = {};
            }
            cpu.d.start_IP = 0xBAD00000; cpu.d.cyc = 0x12345678;
            cpu.start_regs.EIP = 0xBAD00001; cpu.executing_cell = &cells[1];
            cpu.immediate_index = 99;
            std::array<u8,sizeof(cpu.d)> saved{}; memcpy(saved.data(), &cpu.d, sizeof(cpu.d));
            const bool old_fault = direct_system_execute(reference, old_cells);
            const bool new_fault = direct_system_execute(cpu, cells);
            ++cases; faults += new_fault;
            ok = old_fault == new_fault && segment_regs_equal(cpu.regs, reference.regs) &&
                cpu.cycles == reference.cycles && cpu.native_state_mask == reference.native_state_mask &&
                x87_bank_equal(cpu, reference) && !memcmp(mem, reference_mem, 0xC000);
            if (accessed_case)
                ok &= mem[pte_address] == 0x47 && reference_mem[pte_address] == 0x47 &&
                    cpu.tlb[8].tag == 0 && reference.tlb[8].tag == 0;
            if (!new_fault && raw && trial < 3) {
                ++unpublished;
                ok &= cpu.executing_cell == &cells[1] && cpu.immediate_index == 99 &&
                    !memcmp(saved.data(), &cpu.d, sizeof(cpu.d));
            }
            if (!ok) printf("FAIL direct x87 op=%02x modrm=%02x precision=%u note=%u trial=%u mode=%u "
                "fault=%u/%u eip=%08x/%08x cyc=%llu/%llu sw=%04x/%04x top=%u/%u dc=%u/%u\n",
                op,build.modrm,precision,note,trial,mode,new_fault,old_fault,cpu.regs.EIP,reference.regs.EIP,
                (unsigned long long)cpu.cycles,(unsigned long long)reference.cycles,cpu.fpu.sw,reference.fpu.sw,
                cpu.fpu.top,reference.fpu.top,cpu.d.cyc,reference.d.cyc);
            if (!ok && accessed_case)
                printf("  accessed-case pte=%02x/%02x tlb=%08x/%08x mode=%u/%u cw=%04x/%04x "
                       "raw=%u/%u\n", mem[pte_address], reference_mem[pte_address],
                       cpu.tlb[8].tag, reference.tlb[8].tag, cpu.fpu.mode, reference.fpu.mode,
                       cpu.fpu.cw, reference.fpu.cw, cpu.fpu.mmx_raw_mask,
                       reference.fpu.mmx_raw_mask);
            if (!ok && accessed_case)
                printf("  state host=%p/%p phys=%p/%p soft=%u/%u native=%p/%p chainhost=%u/%u "
                       "forced=%u/%u cr0=%08x/%08x cr3=%08x/%08x epoch=%llu/%llu\n",
                       (void *)cpu.host_mmu_window, (void *)reference.host_mmu_window,
                       (void *)cpu.host_mmu_physical_page, (void *)reference.host_mmu_physical_page,
                       cpu.software_mmu_enabled, reference.software_mmu_enabled,
                       cpu.native_state, reference.native_state,
                       cpu.cached_chain_host_mmu, reference.cached_chain_host_mmu,
                       cpu.cached_chain_force_checked, reference.cached_chain_force_checked,
                       cpu.regs.CR0, reference.regs.CR0, cpu.regs.CR3, reference.regs.CR3,
                       (unsigned long long)cpu.mapping_epoch,
                       (unsigned long long)reference.mapping_epoch);
            cpu.cached_chain_active = reference.cached_chain_active = false;
            cpu.executing_cell = reference.executing_cell = nullptr;
        }
        printf("direct x87: %llu cases, %llu guest faults, %llu no-publication checks\n",
            (unsigned long long)cases,(unsigned long long)faults,(unsigned long long)unpublished);
        return ok && cases == 72576 && unpublished > 4000 && faults > 4000;
    }
#if defined(__APPLE__) && defined(__aarch64__)
    inline static core<V> *x87_fault_cpu{};
    inline static typename core<V>::decoded_cell *x87_fault_cell{};
    inline static volatile sig_atomic_t x87_fault_count{}, x87_fault_ok{};
    static bool x87_fault(void *opaque, uint64_t address, el1::fault_context &context) {
                u64 gprs[31];
        memcpy(gprs, context.gpr.data(), sizeof gprs);
        const u64 pc=context.pc;
        ci_fault::identity found{}; auto &cpu=*x87_fault_cpu;
        const bool valid=ci_fault::lookup(pc,gprs,found) && found.cpu==uintptr_t(&cpu) &&
            found.cell==uintptr_t(x87_fault_cell) && !found.dynamic_cycles && found.fixed_cycles==10;
        cpu.host_mmu_fault_publish_pins(gprs,pc,0x8000,true);
        x87_fault_ok=x87_fault_ok && valid && cpu.d.cyc==10 && !cpu.d.string_op &&
            cpu.d.start_IP==0x1234 && cpu.regs.EIP==0x1234;
        x87_fault_count=x87_fault_count+1;
        if (x87_fault_count>1) abort();
        const uintptr_t page=getpagesize();
        if(el1_test_memory::mprotect(reinterpret_cast<void *>(uintptr_t(address)&~(page-1)),page,
                    PROT_READ|PROT_WRITE)) abort();
        // Do not edit the context's PC: resume the exact interrupted load/store.
        return true;
    }

    static bool direct_x87_raw_faults(core<V> &cpu, core<V> &reference,
                                      u8 *reference_mem, u64 &cases) {
        const size_t page=getpagesize(), bytes=4*page;
        auto *window=el1_test_memory::anonymous(bytes, PROT_READ|PROT_WRITE);
        auto *old_read=cpu.host_mmu_window, *old_write=cpu.host_mmu_write_window;

        cpu.host_mmu_window=cpu.host_mmu_write_window=window;
        el1_test_memory::push_handler(&x87_fault, nullptr);
        bool ok=true;
        // Every format, including late pieces of 64/80-bit and environment/BCD transfers.
        for(u16 form : {0x00D8,0x00DC,0x00DA,0x00DE,0x00D9,0x02D9,0x03D9,0x04D9,0x05D9,0x06D9,0x07D9,
                       0x00DB,0x02DB,0x03DB,0x05DB,0x07DB,0x00DD,0x02DD,0x03DD,0x04DD,0x06DD,0x07DD,
                       0x00DF,0x02DF,0x03DF,0x04DF,0x05DF,0x06DF,0x07DF})
        for(u32 before : {0u,1u,2u,4u,8u,9u,12u,24u,28u,40u,80u}) {
            if(!ok) continue;
            // Individual split bus pieces deliberately use checked translation,
            // tested by trial 5 above against the real shared backing RAM. Here
            // the separately protected window probes only raw-access records.
            const u32 unit = form==0x04DF || form==0x06DF ? 1 :
                form==0x00DE || form==0x05D9 || form==0x07D9 || form==0x07DD ||
                form==0x00DF || form==0x02DF || form==0x03DF ? 2 : 4;
            if(before % unit) continue;
            if(form==0x04DD || form==0x06DD) {
                bool split=false;
                for(u32 start=28;start<108;start+=10)
                    split |= (before>start && before<start+4) ||
                             (before>start+4 && before<start+8) ||
                             (before>start+8 && before<start+10);
                if(split) continue; // ten-byte register stride can unalign a later u32
            }
            memset(window,0,bytes); x87_memory_fixture(reference_mem);
            const u32 off=2*page-before;
            memcpy(window+off,reference_mem+0x8000,128);
            memcpy(reference_mem+off,window+off,128);
            x87_fixture(cpu,true,X87::core::NATIVE_FP32,X87::core::NOTE_NONE,0);
            x87_fixture(reference,false,X87::core::NATIVE_FP32,X87::core::NOTE_NONE,0);
            typename core<V>::decoded_cell_build build{};
            build.opcode=form&255; build.subop=form>>8; build.modrm=(build.subop<<3)|5;
            build.osize32=build.asize32=build.ea.address32=true;
            build.has_modrm=build.has_ea=true; build.ea.base=build.ea.index=0xFF;
            build.ea.default_seg=SEG_DS; build.ea.displacement=off; build.length=6; build.modeled_cycles=4;
            typename core<V>::decoded_cell cells[2]{},old_cells[2]{};
            const auto selected=cpu.resolve_cell_exec(build);
            cells[0]=old_cells[0]=build; cells[0].exec=selected;
            old_cells[0].exec=reference.resolve_generic_cell_exec(build);
            cells[1].exec=old_cells[1].exec=&direct_tail_stop;
            const bool old_fault=direct_system_execute(reference,old_cells);
            x87_fault_cpu=&cpu; x87_fault_cell=cells; x87_fault_count=0; x87_fault_ok=1;
            if(el1_test_memory::mprotect(window+2*page,page,PROT_NONE)) abort();
            const bool new_fault=direct_system_execute(cpu,cells);
            if(el1_test_memory::mprotect(window+2*page,page,PROT_READ|PROT_WRITE)) abort();
            ++cases;
            ok=!old_fault && !new_fault && x87_fault_ok && x87_bank_equal(cpu,reference) &&
                cpu.cycles==reference.cycles && cpu.regs.EIP==reference.regs.EIP &&
                !memcmp(window+off,reference_mem+off,128);
            if(!ok) printf("FAIL x87 raw retry form=%04x before=%u host=%d map=%d guest=%u/%u\n",
                form,before,x87_fault_count,x87_fault_ok,new_fault,old_fault);
            cpu.cached_chain_active=reference.cached_chain_active=false;
            cpu.executing_cell=reference.executing_cell=nullptr;
        }
        el1_test_memory::pop_handler(&x87_fault);
        cpu.host_mmu_window=old_read; cpu.host_mmu_write_window=old_write;
        el1_test_memory::munmap(window,bytes);
        printf("direct x87 raw retry: %llu format/boundary cases\n",(unsigned long long)cases);
        return ok && cases==241;
    }
#endif
