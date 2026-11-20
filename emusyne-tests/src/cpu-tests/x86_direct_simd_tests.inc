// Included inside x86_region_test_access. Preserve the decoded CI as the
// semantic oracle while asserting that normal cell bodies do not publish d.
    static bool direct_simd_family(core<V> &cpu, core<V> &reference,
                                   u8 *mem, u8 *reference_mem, u64 &cases) {
        bool ok = true; u64 faults = 0, unpublished = 0, opcodes = 0;
        u64 current_master = 0, reference_master = 0;
        typename core<V>::decoded_block owner{}, reference_owner{};
        owner.cells.resize(2); reference_owner.cells.resize(2);
        owner.instruction_count = reference_owner.instruction_count = 1;
        for (u32 op = 0; op < 256; ++op) {
            if (!(original_mmx_0f(op) || op == 0xAE ||
                  (cpu_traits<V>::isa_sse && katmai_simd_0f(op)))) continue;
            ++opcodes;
            for (u32 shape = 0; shape < 16; ++shape)
            for (u32 prefix = 0; prefix < 4; ++prefix)
            for (u32 trial = 0; trial < 9; ++trial) for (u32 mode = 0; mode < 3; ++mode)
            for (bool stepped : {false,true}) {
                if (!ok) return false;
                const bool raw = mode != 0, expand_down = mode == 2;
                x87_memory_fixture(mem);
                const u32 operand = trial == 7 ? 0x8FFC : 0x8000;
                for (u32 n = 0; n < 512; ++n) mem[operand+n] = u8(n*17+3);
                const u32 valid_mxcsr = 0x1F80;
                memcpy(mem+operand+24, &valid_mxcsr, 4);
                if (op == 0xAE && ((shape & 7) == 2)) {
                    const u32 value = trial == 5 ? 0xFFFFFFFFu : valid_mxcsr;
                    memcpy(mem+operand, &value, 4);
                }
                memcpy(reference_mem, mem, 0xC000);
                for (auto *c : {&cpu, &reference}) {
                    x87_fixture(*c, raw, X87::core::NATIVE_FP32, X87::core::NOTE_NONE, 0);
                    c->regs.CR4 |= (1u << 9) | (1u << 10);
                    c->mxcsr = trial == 8 ? 0 : valid_mxcsr;
                    c->regs.EDI = operand;
                    if (expand_down) {
                        // Win9x's usual DS/ES are base-zero expand-down, not
                        // flat. These must use the same raw projections as JIT
                        // after checking their lower bound, not a software TLB.
                        for (u32 seg : {u32(SEG_DS),u32(SEG_ES)}) {
                            c->segd[seg].ed = true; c->segd[seg].limit = 0x7FFF;
                            c->segd[seg].flat = c->segd[seg].flat_write = false;
                        }
                    }
                    for (u32 n = 0; n < 8; ++n) {
                        c->fpu.mmx[n] = 0x817F0080FFFF0001ull ^ (u64(n) << 24);
                        for (u32 k = 0; k < 4; ++k)
                            c->xmm[n].lane[k] = trial == 8 ? 0x7F800001u :
                                (k & 1 ? 0xC0200000u : 0x3FA00000u) + n;
                    }
                    if (trial == 1) c->fpu.mmx_raw_mask = 0xFF;
                    if (trial == 2) c->fpu.set(0, c->fpu.from_f64_note(0x4330000080000000ull), true);
                    if (trial == 3) c->regs.CR0 |= 8;
                    if (trial == 4) c->regs.CR0 |= 4;
                    if (trial == 5) c->regs.CR4 &= ~(1u << 9);
                    if (trial == 6) {
                        c->segd[SEG_DS].limit = operand + 3;
                        c->segd[SEG_DS].flat = c->segd[SEG_DS].flat_write = false;
                    }
                    c->native_mask_refresh();
                }
                // A SIMD control-state change can leave through the shared block
                // boundary. Give both isolated owners a scheduler clock,
                // including successful stores that retire through that cold exit.
                current_master = reference_master = 0;
                cpu.cached_chain_master_cycles = &current_master;
                reference.cached_chain_master_cycles = &reference_master;
                typename core<V>::decoded_cell_build build{};
                build.opcode = 0x0F; build.opcode2 = op;
                build.rep = prefix == 1 ? 0xF3 : prefix == 2 ? 0xF2 : 0;
                build.osize32 = prefix != 3;
                build.asize32 = build.ea.address32 = trial & 1;
                build.modrm = (shape & 7) << 3 | (shape < 8 ? 5 : 0xC0 | (trial & 7));
                build.subop = (build.modrm >> 3) & 7;
                build.ea.is_reg = shape >= 8; build.has_modrm = build.has_ea = op != 0x77;
                build.ea.base = build.ea.index = 0xFF; build.ea.default_seg = SEG_DS;
                build.ea.displacement = operand; build.length = 6; build.modeled_cycles = 4;
                build.immediate0 = trial * 17; build.immediate_count = 1;
                const auto selected = cpu.resolve_cell_exec(build);
                auto *cells = owner.cells.data(), *old_cells = reference_owner.cells.data();
                // Production retirement settles against the owning decoded
                // block even when a SIMD control write exits the current chain.
                cpu.active_cached_block = &owner;
                reference.active_cached_block = &reference_owner;
                cells[0] = old_cells[0] = build; cells[0].exec = selected;
                old_cells[0].exec = reference.resolve_generic_cell_exec(build, stepped);
                cells[1].exec = old_cells[1].exec = &direct_tail_stop;
                const bool accessed_case = expand_down && !stepped &&
                    op == 0x60 && shape < 8 && trial == 0 && prefix == 0;
                constexpr u32 pte_address = 0x11000 + 8 * 4;
                if (accessed_case) {
                    // Both fixtures already expose this page through their raw
                    // aliases. Model A cleared with that translation retained,
                    // but no software-TLB owner. A mapped PUNPCKLBW load must
                    // not walk again just because CI chose another memory leaf.
                    const u32 pte = 0x8047;
                    memcpy(mem + pte_address, &pte, sizeof pte);
                    memcpy(reference_mem + pte_address, &pte, sizeof pte);
                    cpu.tlb[8] = {}; reference.tlb[8] = {};
                }
                cpu.d.start_IP = 0xBAD00000; cpu.d.cyc = 0x12345678;
                cpu.start_regs.EIP = 0xBAD00001; cpu.executing_cell = &cells[1];
                cpu.immediate_index = 99;
                if (stepped) {
                    // The diagnostic/rare entry has loaded a decoded cell but
                    // has NOT computed its EA. Poison the prior operand so a
                    // missing preparation cannot accidentally pass as a hit.
                    for (auto *c : {&cpu, &reference}) {
                        c->cached_chain_active = false;
                        c->clear_cached_instruction_transients();
                        c->d.start_IP = c->regs.EIP;
                        c->start_regs = c->regs;
                        c->load_cached_cell(c == &cpu ? cells[0] : old_cells[0]);
                        c->d.ea_off = 0x7000;
                        c->d.ea_seg = SEG_DS;
                        c->d.ea_is_reg = !build.ea.is_reg;
                    }
                }
                std::array<u8,sizeof(cpu.d)> saved{}; memcpy(saved.data(), &cpu.d, sizeof(cpu.d));
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
                const u64 old_control_class = cpu.native_x87_control_admission_class(cpu.native_state_mask);
#endif
                // direct_system_execute runs each owner on its own scheduler clock (seeded from
                // cycles): what an owner charged is that clock's advance.
                const u64 reference_before = reference.cycles, current_before = cpu.cycles;
                const bool old_fault = direct_system_execute(reference, old_cells, false, stepped);
                reference_master = direct_system_master - reference_before;
                const bool new_fault = direct_system_execute(cpu, cells, stepped);
                current_master = direct_system_master - current_before;
                if (stepped) {
                    typename core<V>::instruction_context context{};
                    if (!old_fault) (void)reference.finish_instruction(context, old_cells);
                    if (!new_fault) (void)cpu.finish_instruction(context, cells);
                }
                ++cases; faults += new_fault;
                ok = old_fault == new_fault && segment_regs_equal(cpu.regs, reference.regs) &&
                    cpu.cycles == reference.cycles && cpu.native_state_mask == reference.native_state_mask &&
                    cpu.mxcsr == reference.mxcsr && !memcmp(cpu.xmm, reference.xmm, sizeof cpu.xmm) &&
                    x87_bank_equal(cpu, reference) && !memcmp(mem, reference_mem, 0xC000);
                if (accessed_case) {
                    const bool unchanged = mem[pte_address] == 0x47 &&
                        reference_mem[pte_address] == 0x47 && cpu.tlb[8].tag == 0;
                    if (!unchanged) printf("FAIL mapped ED SIMD load changed A/TLB: new=%02x old=%02x tag=%x\n",
                        mem[pte_address], reference_mem[pte_address], cpu.tlb[8].tag);
                    ok &= unchanged;
                }
                bool control_exit = false;
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
                control_exit = !new_fault && !stepped && op == 0xAE && (shape & 7) == 1 &&
                    old_control_class != cpu.native_x87_control_admission_class(cpu.native_state_mask);
                if (control_exit) {
                    const bool boundary_ok = cpu.virtual_end() && current_master == build.modeled_cycles;
                    if (!boundary_ok) printf("FAIL FXRSTOR boundary direct=%u reference=%u master=%llu/%llu expected=%u\n",
                        cpu.virtual_end(), reference.virtual_end(), (unsigned long long)current_master,
                        (unsigned long long)reference_master, build.modeled_cycles);
                    ok &= boundary_ok;
                }
#endif
                // FXRSTOR changing its admission class deliberately publishes an
                // exact prefix and exits. Assert that boundary separately above.
                // MASKMOVQ intentionally preflights selected bytes; it is not a
                // single contiguous store and must not use byte-local elision.
                // A changed FXRSTOR control class deliberately publishes recovery
                // state and ends the owner; continuing raw operations must not.
                if (!new_fault && !stepped && raw && trial < 3 && op != 0xF7 && !control_exit &&
                    !cpu.virtual_end()) {
                    ++unpublished;
                    ok &= cpu.executing_cell == &cells[1] && cpu.immediate_index == 99 &&
                        !memcmp(saved.data(), &cpu.d, sizeof(cpu.d));
                }
                if (!ok) printf("FAIL direct SIMD cpu=%u op=%02x modrm=%02x prefix=%u trial=%u mode=%u stepped=%u "
                    "fault=%u/%u eip=%08x/%08x cyc=%llu/%llu mxcsr=%x/%x top=%u/%u state=%llx/%llx\n",
                    u32(V),op,build.modrm,prefix,trial,mode,stepped,new_fault,old_fault,cpu.regs.EIP,reference.regs.EIP,
                    (unsigned long long)cpu.cycles,(unsigned long long)reference.cycles,cpu.mxcsr,reference.mxcsr,
                    cpu.fpu.top,reference.fpu.top,(unsigned long long)cpu.native_state_mask,
                    (unsigned long long)reference.native_state_mask);
                cpu.cached_chain_active = reference.cached_chain_active = false;
                cpu.executing_cell = reference.executing_cell = nullptr;
                cpu.cached_chain_master_cycles = reference.cached_chain_master_cycles = nullptr;
                cpu.active_cached_block = reference.active_cached_block = nullptr;
            }
        }
        printf("direct SIMD cpu=%u: %llu opcodes, %llu cases, %llu faults, %llu no-publication checks\n",
            u32(V),(unsigned long long)opcodes,(unsigned long long)cases,
            (unsigned long long)faults,(unsigned long long)unpublished);
        return ok && cases == opcodes * 16 * 4 * 9 * 3 * 2 && unpublished > 1000 && faults > 1000;
    }
