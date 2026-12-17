
    static std::vector<u32> baseline_condition_words(u8 cc) {
        std::vector<u32> words;
        const auto packed_bit = [&](u32 word, bool invert) {
            words.push_back(word);
            if (invert) words.push_back(0x5200016bu); // eor w11,w11,#1
        };
        switch (cc & 15) {
            case 0x0: packed_bit(0x531c70cbu, false); break; // OF
            case 0x1: packed_bit(0x531c70cbu, true); break; // !OF
            case 0x2: packed_bit(0x531d74cbu, false); break; // CF
            case 0x3: packed_bit(0x531d74cbu, true); break; // !CF
            case 0x4: packed_bit(0x531e78cbu, false); break; // ZF
            case 0x5: packed_bit(0x531e78cbu, true); break; // !ZF
            case 0x6: words.push_back(0x531d78cbu); break; // CF || ZF
            case 0x7:
                words.insert(words.end(), {0x531d78cbu, 0x7100017fu, 0x1a9f17ebu});
                break;
            case 0x8: packed_bit(0x531f7ccbu, false); break; // SF
            case 0x9: packed_bit(0x531f7ccbu, true); break; // !SF
            case 0xa: case 0xb:
                words.insert(words.end(), {0x12001d8bu, 0x4a4b116bu, 0x4a4b096bu,
                                            0x4a4b056bu, 0x5200016bu, 0x1200016bu});
                if (cc & 1) words.push_back(0x5200016bu);
                break;
            case 0xc: case 0xd:
                words.insert(words.end(), {0x4a460ccbu, 0x531c716bu});
                if (cc & 1) words.push_back(0x5200016bu);
                break;
            case 0xe: case 0xf:
                words.insert(words.end(), {0x4a460ccbu, 0x531c716bu,
                                            0x531e78c9u, 0x2a09016bu});
                if (cc & 1) words.push_back(0x5200016bu);
                break;
        }
        return words;
    }

    // A subtract's host C is x86's CF inverted, and JBE/JA have a host condition, LS/HI, only then.
    static i32 baseline_host_condition(u8 cc, const native_ci::nzcv_effect &host) {
        using E = native_ci::nzcv_effect;
        if (host.what != E::kind::mirrors) return -1;
        static constexpr struct { u8 needs; i8 plain, inverted; } table[16] = {
            {E::V, 6, 6}, {E::V, 7, 7}, // JO VS, JNO VC
            {E::C, 2, 3}, {E::C, 3, 2}, // JB, JAE: CS/CC
            {E::Z, 0, 0}, {E::Z, 1, 1}, // JE EQ, JNE NE
            {E::C | E::Z, -1, 9}, {E::C | E::Z, -1, 8}, // JBE LS, JA HI
            {E::N, 4, 4}, {E::N, 5, 5}, // JS MI, JNS PL
            {0, -1, -1}, {0, -1, -1}, // JP, JNP
            {E::N | E::V, 11, 11}, {E::N | E::V, 10, 10}, // JL LT, JGE GE
            {E::Z | E::N | E::V, 13, 13}, {E::Z | E::N | E::V, 12, 12}}; // JLE LE, JG GT
        const auto &entry = table[cc & 15];
        if (!entry.needs || (host.valid & entry.needs) != entry.needs) return -1;
        return host.carry_inverted ? entry.inverted : entry.plain;
    }

    [[noreturn]] static void baseline_divide_error(
        C *cpu, cell_t *cell, u32 prefix, u32 guest_eip) {
        cpu->prepare_direct_ci_exception(*cell);
        cpu->regs.EIP = guest_eip;
        cpu->start_regs.EIP = guest_eip;
        cpu->d.start_IP = guest_eip;
        cpu->native_settle_prefix = prefix;
        cpu->fault_keep_flags(0);
    }

    template<u8 Vector>
    [[noreturn]] static void baseline_raise_fault(
        C *cpu, cell_t *cell, u32 prefix, u32 guest_eip) {
        cpu->prepare_direct_ci_exception(*cell);
        cpu->regs.EIP = guest_eip;
        cpu->start_regs.EIP = guest_eip;
        cpu->d.start_IP = guest_eip;
        cpu->native_settle_prefix = prefix;
        cpu->fault(Vector);
    }

    template<u8 Vector>
    [[noreturn]] static void baseline_raise_string_fault(
        C *cpu, cell_t *cell, u32 prefix, u32 guest_eip) {
        cpu->prepare_direct_ci_exception(*cell);
        cpu->d.string_op = true;
        cpu->d.cyc = 0;
        cpu->regs.EIP = guest_eip;
        cpu->start_regs.EIP = guest_eip;
        cpu->d.start_IP = guest_eip;
        cpu->native_settle_prefix = prefix;
        cpu->fault(Vector);
    }

    template<u32 Segment>
    static void baseline_segment_load(C *cpu, cell_t *cell, u32 prefix, u32 guest_eip,
                                      u32 selector) {
        const bool virtual_end = cpu->virtual_end();
        cpu->prepare_direct_ci_exception(*cell);
        cpu->regs.EIP = guest_eip;
        cpu->start_regs.EIP = guest_eip;
        cpu->d.start_IP = guest_eip;
        cpu->native_settle_prefix = prefix;
        cpu->set_seg(Segment, static_cast<u16>(selector), true);
        cpu->executing_cell = nullptr;
        cpu->virtual_end() = cpu->virtual_end() || virtual_end;
    }

    // Port I/O in V86, or CPL above IOPL in protected mode: the TSS permission-bitmap walk,
    // which raises #GP or #PF.
    template<u32 Bytes, bool Write, bool Checked>
    static u32 baseline_port_io(C *cpu, cell_t *cell, u32 prefix, u32 guest_eip, u32 port,
                                u32 value) {
        if constexpr (Checked) {
            const bool virtual_end = cpu->virtual_end();
            cpu->prepare_direct_ci_exception(*cell);
            cpu->regs.EIP = guest_eip;
            cpu->start_regs.EIP = guest_eip;
            cpu->d.start_IP = guest_eip;
            cpu->native_settle_prefix = prefix;
            if (!cpu->io_permitted(static_cast<u16>(port), Bytes)) cpu->fault(13);
            cpu->executing_cell = nullptr;
            cpu->virtual_end() = cpu->virtual_end() || virtual_end;
        }
        cpu->regs.EIP = guest_eip + cell->length;
        const u16 address = static_cast<u16>(port);
        if constexpr (Write) {
            if constexpr (Bytes == 1) cpu->io_w8(address, static_cast<u8>(value));
            else if constexpr (Bytes == 2) cpu->io_w16(address, static_cast<u16>(value));
            else cpu->io_w32(address, value);
            return 0;
        } else {
            if constexpr (Bytes == 1) return cpu->io_r8(address);
            else if constexpr (Bytes == 2) return cpu->io_r16(address);
            else return cpu->io_r32(address);
        }
    }

    template<u32 Bytes>
    static void baseline_io_permission(C *cpu, cell_t *cell, u32 prefix, u32 guest_eip,
                                       u32 port, u32) {
        const bool virtual_end = cpu->virtual_end();
        cpu->prepare_direct_ci_exception(*cell);
        cpu->regs.EIP = guest_eip;
        cpu->start_regs.EIP = guest_eip;
        cpu->d.start_IP = guest_eip;
        cpu->native_settle_prefix = prefix;
        if (!cpu->io_permitted(static_cast<u16>(port), Bytes)) cpu->fault(13);
        cpu->executing_cell = nullptr;
        cpu->virtual_end() = cpu->virtual_end() || virtual_end;
    }

    template<bool Write, bool Checked>
    static u64 baseline_port_service(u32 bytes) {
        return bytes == 1 ? reinterpret_cast<u64>(&baseline_port_io<1, Write, Checked>)
             : bytes == 2  ? reinterpret_cast<u64>(&baseline_port_io<2, Write, Checked>)
                          : reinterpret_cast<u64>(&baseline_port_io<4, Write, Checked>);
    }

    // CLTS clears CR0.TS.
    static void baseline_mask_refresh(C *cpu) { cpu->native_mask_refresh(); }

    template<u32 N>
    static void baseline_write_control(C *cpu, cell_t *cell, u32, u32 guest_eip, u32 value) {
        cpu->regs.EIP = guest_eip + cell->length;
        if constexpr (N == 0) cpu->write_cr0(value);
        else if constexpr (N == 3) cpu->write_cr3(value);
        else cpu->write_cr4(value);
    }

    static void baseline_invlpg(C *cpu, cell_t *cell, u32, u32 guest_eip, u32 linear) {
        cpu->regs.EIP = guest_eip + cell->length;
        cpu->invalidate_tlb(linear);
    }

    // DR7 or its DR5 alias.
    static void baseline_write_dr7(C *cpu, cell_t *, u32, u32, u32 value) {
        if (value & 0xFFu)
            X86_UNEMULATED("DR7=%08x arms a hardware breakpoint, but this core never "
                           "compares addresses against DR0-DR3: it will never fire", value);
        cpu->regs.DR7 = value;
    }

    template<u16 Code>
    static void baseline_far(C *cpu, cell_t *cell, u32 prefix, u32 guest_eip, u32 target,
                             u32 selector) {
        cpu->prepare_direct_ci_exception(*cell);
        cpu->regs.EIP = guest_eip;
        cpu->start_regs.EIP = guest_eip;
        cpu->d.start_IP = guest_eip;
        cpu->native_settle_prefix = prefix;
        cpu->far_service(*cell, Code, target, static_cast<u16>(selector));
        cpu->executing_cell = nullptr;
    }

    // LLDT/LTR/VERR/VERW/LAR/LSL: descriptor-table walks that can raise #GP, #NP or #PF.
    template<u8 Op2, u32 Sub>
    static void baseline_descriptor(C *cpu, cell_t *cell, u32 prefix, u32 guest_eip,
                                    u32 selector) {
        const bool virtual_end = cpu->virtual_end();
        cpu->prepare_direct_ci_exception(*cell);
        cpu->regs.EIP = guest_eip;
        cpu->start_regs.EIP = guest_eip;
        cpu->d.start_IP = guest_eip;
        cpu->native_settle_prefix = prefix;
        cpu->descriptor_instruction(Op2, Sub, static_cast<u16>(selector), cell->osize32,
                                    (cell->modrm >> 3) & 7);
        cpu->executing_cell = nullptr;
        cpu->virtual_end() = cpu->virtual_end() || virtual_end;
        cpu->regs.EIP = guest_eip + cell->length;
    }

    // FWAIT with an unmasked exception pending: #MF, or FERR# toward IRQ 13 with CR0.NE clear.
    static void baseline_fpu_error(C *cpu, cell_t *cell, u32 prefix, u32 guest_eip, u32) {
        const bool virtual_end = cpu->virtual_end();
        cpu->prepare_direct_ci_exception(*cell);
        cpu->regs.EIP = guest_eip;
        cpu->start_regs.EIP = guest_eip;
        cpu->d.start_IP = guest_eip;
        cpu->native_settle_prefix = prefix;
        cpu->fpu_error();
        cpu->executing_cell = nullptr;
        cpu->virtual_end() = cpu->virtual_end() || virtual_end;
        cpu->regs.EIP = guest_eip + cell->length;
    }

    // RDPMC, with its CR4.PCE and counter-index #GP.
    static void baseline_rdpmc(C *cpu, cell_t *cell, u32 prefix, u32 guest_eip, u32) {
        const bool virtual_end = cpu->virtual_end();
        cpu->prepare_direct_ci_exception(*cell);
        cpu->regs.EIP = guest_eip;
        cpu->start_regs.EIP = guest_eip;
        cpu->d.start_IP = guest_eip;
        cpu->native_settle_prefix = prefix;
        cpu->rdpmc_instruction();
        cpu->executing_cell = nullptr;
        cpu->virtual_end() = cpu->virtual_end() || virtual_end;
        cpu->regs.EIP = guest_eip + cell->length;
    }

    template<bool Exit>
    static void baseline_sysenter(C *cpu, cell_t *cell, u32 prefix, u32 guest_eip, u32, u32) {
        cpu->prepare_direct_ci_exception(*cell);
        cpu->regs.EIP = guest_eip;
        cpu->start_regs.EIP = guest_eip;
        cpu->d.start_IP = guest_eip;
        cpu->native_settle_prefix = prefix;
        cpu->sysenter_instruction(Exit);
        cpu->executing_cell = nullptr;
    }

    static void baseline_hypercall(C *cpu, cell_t *cell, u32 prefix, u32 guest_eip, u32 fn) {
        cpu->prepare_direct_ci_exception(*cell);
        cpu->regs.EIP = guest_eip;
        cpu->start_regs.EIP = guest_eip;
        cpu->d.start_IP = guest_eip;
        cpu->native_settle_prefix = prefix;
        cpu->regs.EIP = guest_eip + cell->length;
        cpu->executing_cell = nullptr;
        cpu->native_settle_dynamic = 0;
        if (!cpu->hypercall || !cpu->call_hypercall(static_cast<u8>(fn)))
            cpu->fault(6);
    }

    // RDMSR/WRMSR over EDX:EAX/ECX; an unknown or read-only index raises #GP.
    template<bool Write>
    static void baseline_msr(C *cpu, cell_t *cell, u32 prefix, u32 guest_eip, u32) {
        const bool virtual_end = cpu->virtual_end();
        cpu->prepare_direct_ci_exception(*cell);
        cpu->regs.EIP = guest_eip;
        cpu->start_regs.EIP = guest_eip;
        cpu->d.start_IP = guest_eip;
        cpu->native_settle_prefix = prefix;
        cpu->msr_instruction(Write);
        cpu->executing_cell = nullptr;
        cpu->virtual_end() = cpu->virtual_end() || virtual_end;
        cpu->regs.EIP = guest_eip + cell->length;
    }
    enum baseline_segment_load_kind : u8 {
        segment_load_move, segment_load_pop, segment_load_pointer, segment_load_none };
    struct baseline_segment_load_shape {
        u32 segment{};
        baseline_segment_load_kind form{segment_load_none};
    };
    static baseline_segment_load_shape baseline_segment_load_form(const cell_t &cell) {
        if (cell.has_lock || cell.immediate_count) return {};
        const bool memory = cell.has_modrm && !cell.ea.is_reg;
        switch (cell.opcode) {
            case 0x8e: {
                if (!cell.has_modrm) return {};
                const u32 segment = (cell.modrm >> 3) & 7;
                if (segment == SEG_ES || segment == SEG_SS || segment == SEG_DS ||
                    segment == SEG_FS || segment == SEG_GS) return {segment, segment_load_move};
                return {};
            }
            case 0x07: return {SEG_ES, segment_load_pop};
            case 0x17: return {SEG_SS, segment_load_pop};
            case 0x1f: return {SEG_DS, segment_load_pop};
            case 0xc4: return memory ? baseline_segment_load_shape{SEG_ES, segment_load_pointer}
                                     : baseline_segment_load_shape{};
            case 0xc5: return memory ? baseline_segment_load_shape{SEG_DS, segment_load_pointer}
                                     : baseline_segment_load_shape{};
            case 0x0f: break;
            default: return {};
        }
        switch (cell.opcode2) {
            case 0xa1: return {SEG_FS, segment_load_pop};
            case 0xa9: return {SEG_GS, segment_load_pop};
            case 0xb2: case 0xb4: case 0xb5:
                if (!memory) return {};
                return {cell.opcode2 == 0xb2 ? u32{SEG_SS} : cell.opcode2 == 0xb4
                            ? u32{SEG_FS} : u32{SEG_GS},
                        segment_load_pointer};
            default: return {};
        }
    }

    static void baseline_popf_service(C *cpu) {
        cpu->native_mask_refresh();
        if (C::traits::isa386 && cpu->regs.F.RF) cpu->rf_pending_clear = true;
        cpu->request_pending_interrupt_boundary();
    }

    static void baseline_deferred_fetch(C *cpu, cell_t *cell, u32 prefix, u32 guest_eip,
                                        typename C::host_dispatch_owner *owner, u32 index) {
        cpu->native_deferred_fetch(*cell, prefix, guest_eip,
                                   __atomic_load_n(&owner->owner, __ATOMIC_ACQUIRE), index);
    }

    static void baseline_x87_exact(C *cpu, cell_t *cell, u32 prefix, u32 guest_eip,
                                   u64 operand, u32 bytes, u64) {
        auto *st = static_cast<state *>(cpu->native_state);
        st->x87_exact_arms++;
        const bool reg = (cell->modrm & 0xc0) == 0xc0;
        st->x87_exact_forms[(cell->opcode & 7u) << 7 | (cell->modrm & 0x38u) << 1 |
                            (reg ? 8u | (cell->modrm & 7u) : 0u)]++;
        cpu->native_x87_exact(*cell, prefix, guest_eip, operand, bytes);
    }

    static u64 baseline_service(C *cpu, native_block *artifact, u32 site, u32 eip_base,
                                u64 operand, u32 bytes, u64 operand_high) {
        const auto &service = artifact->service_sites[site];
        cpu->cycles += service.prefix;
        cpu->native_service_fault_site = service.fault_site;
        service.service(cpu, service.cell, service.prefix, eip_base + service.guest_offset,
                        operand, bytes, operand_high);
        return u64{service.gate_cycles} << 32 | service.next_offset;
    }

    static void baseline_simd_exact(C *cpu, cell_t *cell, u32 prefix, u32 guest_eip,
                                    u64 operand, u32 bytes, u64 operand_high) {
        auto *st = static_cast<state *>(cpu->native_state);
        st->simd_exact_calls++;
        const u32 rep = cell->rep == 0xf3 ? 2u : cell->rep == 0xf2 ? 3u : 0u;
        st->simd_exact_forms[(cell->has_modrm && !cell->ea.is_reg ? 2048u : 0u) | rep << 9 |
                             (cell->osize32 ? 0u : 256u) | cell->opcode2]++;
        cpu->native_simd_exact(*cell, prefix, guest_eip, operand, operand_high, bytes);
        cpu->fpu.apply_sse_rounding(cpu->mxcsr >> 13);
    }

    static void baseline_irq_boundary(C *cpu) { cpu->request_pending_interrupt_boundary(); }

    // The next instruction starts beyond CS's limit: #GP at that boundary.
    static void baseline_post_fetch_fault(C *cpu, cell_t *cell, u32 prefix, u32 next_eip) {
        cpu->prepare_direct_ci_exception(*cell);
        cpu->native_settle_prefix = prefix;
        cpu->regs.EIP = next_eip;
        cpu->d.trap_pending = false;
        cpu->do_interrupt(13, 0, false, true);
        cpu->d.delivering = false;
        cpu->executing_cell = nullptr;
    }

    struct baseline_template_library {
        static constexpr u64 P_IMMEDIATE = 1;
        static constexpr u64 P_SOURCE = 2;
        static constexpr u64 P_DESTINATION = 3;
        static constexpr u64 P_BLOCK_BYTES = 4;
        static constexpr u64 P_MODELED_SUM = 5;
        static constexpr u64 P_EIP = 6;
        static constexpr u64 P_CYCLES = 7;
        static constexpr u64 P_MASTER = 8;
        static constexpr u64 P_DEADLINE = 9;
        static constexpr u64 P_APERTURE = 10;
        static constexpr u64 P_FORCED_BOUNDARY = 11;
        static constexpr u64 P_VIRTUAL_END = 12;
        static constexpr u64 P_ACCESS_CPL = 13;
        static constexpr u64 P_DECODE_RESET = 14;
        static constexpr u64 P_CS = 17;
        static constexpr u64 P_START_CS = 18;
        static constexpr u64 P_RESTART_EIP_ONLY = 19;
        static constexpr u64 P_DISPLACEMENT = 20;
        static constexpr u64 P_BASE = 21;
        static constexpr u64 P_INDEX = 22;
        static constexpr u64 P_READ_WINDOW = 23;
        static constexpr u64 P_WRITE_WINDOW = 24;
        static constexpr u64 P_BRANCH_TARGET = 25;
        static constexpr u64 P_FALLTHROUGH = 26;
        static constexpr u64 P_SEGMENT_SELECTOR = 27;
        static constexpr u64 P_COUNT = 28;
        static constexpr u64 P_MULTIPLIER = 29;
        static constexpr u64 P_ACCUMULATOR = 30;
        static constexpr u64 P_DF = 31;
        static constexpr u64 P_IF = 32;
        static constexpr u64 P_APIC_BASE = 33;
        static constexpr u64 P_STACK = 34;
        static constexpr u64 P_INHIBIT = 36;
        static constexpr u64 P_HALTED = 37;
        static constexpr u64 P_GATE_PIN = 64;
        static constexpr u64 P_GATE_IF = 65;
        static constexpr u64 P_GATE_EIP = 66;
        static constexpr u64 P_GATE_EIP_SLOT = 67;
        static constexpr u64 P_GATE_CYCLES = 68;
        static constexpr u64 P_GATE_NBP = 69;
        static constexpr u64 P_GATE_NBCI = 70;
        static constexpr u64 P_SERVICE = 71;
        static constexpr u64 P_F_TF = 72;
        static constexpr u64 P_F_IOPL = 73;
        static constexpr u64 P_F_NT = 74;
        static constexpr u64 P_F_AC = 75;
        static constexpr u64 P_F_ID = 76;
        static constexpr u64 P_DIV_HIGH = 35;
        static constexpr u64 P_EXC_GPR_OFFSET = 40;
        static constexpr u64 P_EXC_NZCV = 48;
        static constexpr u64 P_EXC_PA = 49;
        static constexpr u64 P_EXC_PINS_LIVE = 50;
        static constexpr u64 P_EXC_CELL = 51;
        static constexpr u64 P_EXC_GUEST_EIP = 52;
        static constexpr u64 P_EXC_PREFIX = 53;
        static constexpr u64 P_EXC_HELPER = 54;
        static constexpr u64 P_DIV_NATIVE_BODY = 55;
        static constexpr u64 P_GDTR_BASE = 80;
        static constexpr u64 P_GDTR_LIMIT = 81;
        static constexpr u64 P_LDTR_BASE = 82;
        static constexpr u64 P_LDTR_LIMIT = 83;
        static constexpr u64 P_TLB_POINTER = 84;
        static constexpr u64 P_TLB_STRIDE = 85;
        static constexpr u64 P_TE_TAG = 86;
        static constexpr u64 P_TE_HOST = 87;
        static constexpr u64 P_KEY_CPL = 88;
        static constexpr u64 P_SEGD = 89;
        static constexpr u64 P_SG_BASE = 90;
        static constexpr u64 P_SG_LIMIT = 91;
        static constexpr u64 P_SG_DB = 92;
        static constexpr u64 P_SG_WR = 93;
        static constexpr u64 P_SG_ED = 94;
        static constexpr u64 P_SG_FLAT = 95;
        static constexpr u64 P_SG_FLATW = 96;
        static constexpr u64 P_SG_VALID = 97;
        static constexpr u64 P_SG_PL = 98;
        static constexpr u64 P_SEGSEL = 99;
        static constexpr u64 P_MASK_WORD = 100;
        static constexpr u64 P_MASK_REG = 101;
        static constexpr u64 P_RETURN_REG = 102;
        static constexpr u64 P_CLOCK_BIAS = 103;
        static constexpr u64 P_BUDGET_REG = 104;
        static constexpr u64 P_STR_COUNT = 105;
        static constexpr u64 P_STR_SOURCE = 106;
        static constexpr u64 P_STR_DEST = 107;
        static constexpr u64 P_REP_START = 108;
        static constexpr u64 P_REP_ITER = 109;
        static constexpr u64 P_REP_BASE = 110;
        static constexpr u64 P_REP_NEXT = 111;
        static constexpr u64 P_REP_REWIND = 112;
        static constexpr u64 P_EIP_BASE = 113;
        static constexpr u64 P_SYS_FIELD = 114;
        static constexpr u64 P_TABLE_LIMIT = 115;
        static constexpr u64 P_TABLE_BASE = 116;
        static constexpr u64 P_CR0 = 117;
        static constexpr u64 P_CR4 = 118;
        static constexpr u64 P_TSC_OFFSET = 119;
        static constexpr u64 P_TSC_EPOCH_CYCLES = 120;
        static constexpr u64 P_TSC_EPOCH_VALUE = 121;
        static constexpr u64 P_TSC_DENOMINATOR = 122;
        static constexpr u64 P_TSC_NUMERATOR = 123;
        static constexpr u64 P_TSC_DIVISOR = 124;
        static constexpr u64 P_FSW = 125;
        static constexpr u64 P_STR_PORT = 126; // EDX: the INS/OUTS port
        static constexpr u64 P_PORT_VALUE = 127;
        static constexpr u64 P_PERMISSION = 128;
        static constexpr u64 P_HYPER_AREA = 129;
        static constexpr u64 P_CALLSITE = 130;
        static constexpr u64 P_CS_BASE = 131;
        // SEG0 compares the operand's last byte HI against the limit, ED0 its first byte LS;
        // #GP or #SS.
        static constexpr u64 P_SEG_LIMIT = 132;
        static constexpr u64 P_SEG_BASE = 133;
        static constexpr u64 P_SEG_COMPARE = 134;
        static constexpr u64 P_SEG_CONDITION = 135;
        static constexpr u64 P_SEG_FAULT = 136;
        // Stack accesses through SS always #SS; for a 16-bit SS, SP wraps; only SP is written.
        static constexpr u64 P_SS_LIMIT = 137;
        static constexpr u64 P_SS_BASE = 138;
        static constexpr u64 P_SS_COMPARE = 139;
        static constexpr u64 P_SS_CONDITION = 140;
        static constexpr u64 P_SS_FAULT = 141;
        static constexpr u64 P_SS_WIDTH = 142;
        // A string destination, ES:(E)DI: #GP.
        static constexpr u64 P_ES_LIMIT = 143;
        static constexpr u64 P_ES_BASE = 144;
        static constexpr u64 P_ES_COMPARE = 145;
        static constexpr u64 P_ES_CONDITION = 146;
        static constexpr u64 P_ES_FAULT = 147;
        // A near branch target's width: o16 wraps.
        static constexpr u64 P_BRANCH_WIDTH = 148;
        static constexpr u64 P_CS_LIMIT = 149;
        static constexpr u64 P_FETCH_NEXT = 150;
        static constexpr u64 P_CS_WRAP = 151;
        static constexpr u64 P_CHECKED_SERVICE = 152;
        static constexpr u64 P_SELF_WRITTEN = 153;
        static constexpr u64 P_DEFERRED_OWNER = 154;
        static constexpr u64 P_DEFERRED_INDEX = 155;
        static constexpr u64 P_CONTINUATION = 156;
        static constexpr u64 P_FTOP = 158;
        static constexpr u64 P_FTAG = 159;
        static constexpr u64 P_FST_F = 160;
        static constexpr u64 P_FST_D = 161;
        static constexpr u64 P_FWIDE = 162;
        static constexpr u64 P_FMMX_RAW = 163;
        static constexpr u64 P_FHOST_PENDING = 164;
        static constexpr u64 P_X87_NOTE = 165;
        static constexpr u64 P_NOTE_CS = 167;
        static constexpr u64 P_NOTE_SEG = 168;
        static constexpr u64 P_FNOTE_INS = 169;
        static constexpr u64 P_FNOTE_DATA = 170;
        static constexpr u64 P_NSM_NARROW = 171;
        static constexpr u64 P_NSM_WIDE = 172;
        static_assert(C::NSM_X87_NARROW == 1ull << 49 && C::NSM_X87_WIDE == 1ull << 50);
        static constexpr u64 P_X87_SERVICE = 173;
        static constexpr u64 P_FCW = 174;
        static constexpr u64 P_X87_STI = 175;
        static constexpr u64 P_X87_AX = 176;
        static constexpr u64 P_MXCSR = 177;
        static constexpr u64 P_SIMD_DST = 178;
        static constexpr u64 P_SIMD_DST_HI = 179;
        static constexpr u64 P_SIMD_SRC = 180;
        static constexpr u64 P_SIMD_SRC_HI = 181;
        static constexpr u64 P_SIMD_GPR = 182;
        static constexpr u64 P_SIMD_COUNT = 183;
        static constexpr u64 P_SIMD_INDEX_LO = 184;
        static constexpr u64 P_SIMD_INDEX_HI = 185;
        static constexpr u64 P_SERVICE_SITE = 186;
        static constexpr u64 P_ESTIMATES = 230, P_ESTIMATES_PAGE = 231, // native_estimates, below and above bit 12
                             P_ESTIMATES_ROOT_PAGE = 232; // and RSQRT's, 4096 bytes on
        static constexpr u64 P_SERVICE_ARTIFACT = 187;
        static constexpr u64 P_FHOST_VALID = 188;
        static constexpr u64 P_FHOST_APPLIED = 189;
        static constexpr u64 P_REP_YIELD = 190;
        // A write to a segment that is not writable: #GP even through SS, whose limit faults
        // are #SS.
        static constexpr u64 P_SEG_VALID = 191, P_SEG_ED = 192, P_SEG_DB = 193, P_SEG_WR = 194;
        static constexpr u64 P_SS_VALID = 195, P_SS_ED = 196, P_SS_DB = 197, P_SS_WR = 198;
        static constexpr u64 P_ES_VALID = 199, P_ES_ED = 200, P_ES_DB = 201, P_ES_WR = 202;
        static constexpr u64 P_WR_FAULT = 203;
        static constexpr u64 P_OWNER_REQUIRED = 204;
        static constexpr u64 P_LOOP_CS_BASE = 205, P_LOOP_LINEAR = 206;
        static constexpr u64 P_WAIT_PARKED = 221, P_WAIT_IDLE_TICKS = 222, P_WAIT_IDLES = 223,
                             P_WAIT_LOOP_CYCLES = 224, P_WAIT_CYCLE_FROM = 225,
                             P_WAIT_CYCLE_BUDGET = 226, P_WAIT_DELTA = 227, P_WAIT_COST = 228,
                             P_WAIT_PARK = 229;
        static constexpr u64 P_DYNAMIC_COUNTER_START = 208, P_DYNAMIC_TSC_BASE = 209,
                             P_DYNAMIC_TSC_PER_TICK = 210;
        static constexpr u64 P_REP_CHECKPOINT = 211;
        static constexpr u64 P_RF_PENDING = 212, P_PIN_NMI = 213;
        static constexpr u64 P_X87_CONST = 214, P_FMMX = 215, P_FST_RAW = 216,
                             P_X87_BANK_KIND = 217;
        static constexpr u64 P_UPGRADE_COUNTER = 218, P_UPGRADE_RING = 220;

        struct a64_cross_link {
            size_t source, target;
            bool target_cold;
        };
        struct a64_fragment {
            std::span<const u32> words;
            std::span<const native_ci::patch> patches;
            std::span<const native_ci::recovery_site> recovery;
            size_t split;
            std::span<const a64_cross_link> links;
            const a64_fragment *warm{}, *hot{};
        };
        struct outlined_code {
            struct link {
                size_t source;
                bool source_cold;
                size_t target;
                bool target_cold;
            };
            std::vector<u32> words;
            std::vector<native_ci::patch> patches;
            std::vector<link> links;
            void enter(size_t source, size_t target) { links.push_back({source, false, target, true}); }
        };

        native_ci::instruction_template prefix;
        native_ci::instruction_template region_prefix;
        native_ci::instruction_template counted_prefix;
        native_ci::instruction_template counted_region_prefix;
        native_ci::instruction_template suffix[2][2];
        native_ci::instruction_template suffix_dynamic[2][2], region_suffix_dynamic;
        native_ci::instruction_template suffix_loop[2][2][2], suffix_loop_dynamic[2][2];
        size_t suffix_loop_back[2][2][2]{}, suffix_loop_dynamic_back[2][2]{};
        native_ci::instruction_template suffix_wait_loop[2][2], suffix_wait_cycle[2][2];
        native_ci::instruction_template region_suffix;
        native_ci::instruction_template nop;
        native_ci::instruction_template mov8_rr[2][2];
        native_ci::instruction_template mov16_rr;
        native_ci::instruction_template mov32_rr;
        native_ci::instruction_template mov8_imm[2];
        native_ci::instruction_template mov16_imm;
        native_ci::instruction_template mov32_imm;
        native_ci::instruction_template mov_segment_reg[2]; // destination 16/32
        // [source bits: 8/16][signed][source high-byte][destination bits: 16/32]
        native_ci::instruction_template mov_extend[2][2][2][2];
        native_ci::instruction_template xchg8_rr[2][2];
        native_ci::instruction_template xchg16_rr;
        native_ci::instruction_template xchg32_rr;
        native_ci::instruction_template bswap16;
        native_ci::instruction_template bswap32;
        native_ci::instruction_template conv98[2]; // CBW / CWDE
        native_ci::instruction_template bcd_adjust[4]; // DAA / DAS / AAA / AAS
        native_ci::instruction_template conv99[2]; // CWD / CDQ
        native_ci::instruction_template setcc_reg[16][2];
        // ADD/OR/ADC/SBB/AND/SUB/XOR/CMP/TEST.  Width is 8/16/32;
        // byte source/destination select the high alias.
        native_ci::instruction_template scalar_alu_rr[9][3][2][2];
        native_ci::instruction_template scalar_alu_imm[9][3][2];
        native_ci::instruction_template scalar_alu_reg_mem[9][3][2][2][2][2][2][4];
        native_ci::instruction_template scalar_alu_mem_reg[9][3][2][2][2][2][2][4];
        native_ci::instruction_template scalar_alu_mem_imm[9][3][2][2][2][2][4];
        // INC, DEC, NOT, NEG.
        native_ci::instruction_template scalar_unary_reg[4][3][2];
        native_ci::instruction_template scalar_unary_mem[4][3][2][2][2][4];
        // Group-2 ROL/ROR/RCL/RCR/SHL/SHR/SAL/SAR. Count source is immediate/one or CL.
        native_ci::instruction_template scalar_shift_reg[8][3][2][2];
        native_ci::instruction_template scalar_shift_mem[8][3][2][2][2][4][2];
        // SHLD/SHRD: [left/right][word/dword][immediate/CL].
        native_ci::instruction_template scalar_dshift_reg[2][2][2];
        native_ci::instruction_template scalar_dshift_mem[2][2][2][2][2][4][2];
        // Two/three-operand IMUL: [word/dword][register/immediate multiplier].
        native_ci::instruction_template scalar_imul_reg[2][2];
        native_ci::instruction_template scalar_imul_mem[2][2][2][2][2][4][2];
        // BSF/BSR: [forward/reverse][word/dword].
        native_ci::instruction_template scalar_bitscan_reg[2][2];
        native_ci::instruction_template scalar_bitscan_mem[2][2][2][2][2][2][4];
        // XADD/CMPXCHG: [byte/word/dword][source high-byte][destination high-byte].
        native_ci::instruction_template scalar_xadd_reg[3][2][2];
        native_ci::instruction_template scalar_xadd_mem[3][2][2][2][2][4];
        native_ci::instruction_template scalar_cmpxchg_reg[3][2][2];
        native_ci::instruction_template scalar_cmpxchg_mem[3][2][2][2][2][4];
        // BT/BTS/BTR/BTC: [operation][word/dword][register/immediate index].
        native_ci::instruction_template scalar_bt_reg[4][2][2];
        native_ci::instruction_template scalar_bt_mem[4][2][2][2][2][2][2][4];
        // P6 conditional moves: [condition][word/dword].
        native_ci::instruction_template scalar_cmov_reg[16][2];
        native_ci::instruction_template scalar_cmov_mem[16][2][2][2][2][2][4];
        // One-operand MUL/IMUL: [unsigned/signed][byte/word/dword][source high].
        native_ci::instruction_template scalar_mul_reg[2][3][2];
        native_ci::instruction_template scalar_mul_mem[2][3][2][2][2][2][4];
        // DIV/IDIV: [unsigned/signed][byte/word/dword][high-byte source].
        native_ci::instruction_template scalar_div_reg[2][3][2][2];
        native_ci::instruction_template scalar_div_mem[2][3][2][2][2][2][2][4];
        native_ci::instruction_template scalar_cmpxchg8b_mem[2][2][2][4];
        native_ci::instruction_template sahf;
        native_ci::instruction_template lahf;
        native_ci::instruction_template carry_control[3]; // CMC, CLC, STC
        native_ci::instruction_template direction_control[2]; // CLD, STD
        native_ci::instruction_template interrupt_clear;
        native_ci::instruction_template cpuid[2];
        native_ci::instruction_template aam;
        native_ci::instruction_template aam_zero[2];
        native_ci::instruction_template exception_only[2];
        native_ci::instruction_template deferred_fetch;
        native_ci::instruction_template interrupt_set;
        native_ci::instruction_template interrupt_set_shadow;
        native_ci::instruction_template halt;
        native_ci::instruction_template fetch_check[2];
        native_ci::instruction_template pushf[2]; // o16 / o32
        native_ci::instruction_template popf[2][2][2]; // [o32][IOPL locked][IF locked]
        native_ci::instruction_template pusha[2], popa[2]; // o16 / o32
        native_ci::instruction_template bound[2][2][2][2][2][2][4];
        native_ci::instruction_template arpl_reg;
        native_ci::instruction_template arpl_mem[2][2][2][4]; // [a16][base][index][scale]
        native_ci::instruction_template enter[2][32]; // [o32][nesting level]
        native_ci::instruction_template segment_load_reg[5][2];
        native_ci::instruction_template segment_load_mem[5][2][2][2][2][2][4];
        native_ci::instruction_template segment_pop[5][2][2];
        native_ci::instruction_template segment_pointer[4][2][2][2][2][2][2][4];
        enum x87_form : u32 {
            X87_FLD32, X87_FLD64, X87_FST32, X87_FSTP32, X87_FST64, X87_FSTP64,
            // ST(0) = ST(0) op m32 / m64 (D8 / DC /0,/1,/4-/7): add, mul, sub, subr, div, divr.
            X87_ARITH32, X87_ARITH64 = X87_ARITH32 + 6,
            X87_FCOM32 = X87_ARITH64 + 6, X87_FCOMP32, X87_FCOM64, X87_FCOMP64,
            X87_FILD32, X87_FILD64,
            // FIST m32, FISTP m32, FISTP m64, FLDCW m16, FNSTCW m16.
            X87_FIST32, X87_FISTP32, X87_FISTP64, X87_FLDCW, X87_FNSTCW,
            // ST(0) = ST(0) op m32int (DA) / m16int (DE), as the m32 forms' ops.
            X87_IARITH32, X87_IARITH16 = X87_IARITH32 + 6,
            // FICOM/FICOMP m32int (DA /2, /3) and m16int (DE /2, /3), FILD m16, FIST/FISTP m16.
            X87_FICOM32 = X87_IARITH16 + 6, X87_FICOMP32, X87_FICOM16, X87_FICOMP16,
            X87_FILD16, X87_FIST16, X87_FISTP16,
            X87_FNSTSW, // FNSTSW m16 (DD /7)
            X87_FORMS
        };
        native_ci::instruction_template x87_address[2][2][2][2][2][4][5];
        native_ci::instruction_template x87_body[X87_FORMS][3][4];
        // Each x87 form without its opening CR0.TS/EM test, for cells after X87_PROVES_GUARD.
        native_ci::instruction_template x87_body_warm[X87_FORMS][3][4];
        // Register forms: arithmetic [form: st0 D8, sti DC, pop DE][op: add, mul, sub, subr,
        // div, divr], then FXCH, FLD ST(i), FST ST(i), FSTP ST(i). FFREE, the register compares
        // [FCOM, FCOMP, FCOMPP, FUCOM, FUCOMP, FUCOMPP] and the FLD constants follow.
        enum x87_register_kind : u32 {
            X87R_ARITH, X87R_FXCH = X87R_ARITH + 18, X87R_FLDST, X87R_FSTST, X87R_FSTPST,
            X87R_FNSTSW, X87R_FCHS, X87R_FABS, X87R_FSQRT, X87R_FFREE, X87R_FCOM,
            X87R_FLDC = X87R_FCOM + 6, X87R_FRNDINT,
            // FCOMI, FUCOMI, FCOMIP, FUCOMIP; FCMOVB/E/BE/U/NB/NE/NBE/NU; FTST, FXAM, FINCSTP,
            // FDECSTP, FNOP, FNCLEX.
            X87R_FCOMI, X87R_FCMOV = X87R_FCOMI + 4, X87R_FTST = X87R_FCMOV + 8, X87R_FXAM,
            X87R_FINCSTP, X87R_FDECSTP, X87R_FNOP, X87R_FNCLEX, X87R_KINDS
        };
        native_ci::instruction_template x87_register[X87R_KINDS][3][3];
        native_ci::instruction_template x87_register_warm[X87R_KINDS][3][3];
        native_ci::instruction_template x87_call;
        native_ci::instruction_template service_thunk;
        native_ci::instruction_template x87_run_prologue;
        static constexpr u32 SIMD_MMX_BIN_OPS = 52, SIMD_SSE_ARITH_OPS = 4,
                             SIMD_SSE_LANE_OPS = 7;
        enum simd_form : u32 {
            // rr64, load64, load32, store64, store32, gpr_in, gpr_out
            SIMD_MMX_MOVE, SIMD_EMMS = SIMD_MMX_MOVE + 7,
            SIMD_MMX_BIN, // [reg, mem][op]
            SIMD_MMX_SHIFT_IMM = SIMD_MMX_BIN + 2 * SIMD_MMX_BIN_OPS, // psrlw psraw psllw
                                                  // psrld psrad pslld psrlq psllq
            // rr64, load64, store64, rr128, load128, load128a, store128, store128a
            SIMD_SSE_MOVE = SIMD_MMX_SHIFT_IMM + 8,
            SIMD_SSE_ARITH = SIMD_SSE_MOVE + 8, // [reg, mem][add, mul, sub, div]
            SIMD_SSE_LANES = SIMD_SSE_ARITH + 2 * SIMD_SSE_ARITH_OPS, // [reg, mem][and, andn,
                                                  // or, xor, unpcklps, unpckhps, shufps]
            SIMD_CVTPI2PS = SIMD_SSE_LANES + 2 * SIMD_SSE_LANE_OPS, // [reg, mem]
            SIMD_CVTPS2PI = SIMD_CVTPI2PS + 2, // [reg, mem][CVTPS2PI, CVTTPS2PI]
            SIMD_SSE_MOVMSK = SIMD_CVTPS2PI + 4, // MOVMSKPS r32, xmm
            SIMD_SSE_MOVSS, // rr32, load32, store32
            SIMD_SSE_ARITH_SS = SIMD_SSE_MOVSS + 3, // [reg, mem][add, mul, sub, div]
            SIMD_SSE_MINMAX = SIMD_SSE_ARITH_SS + 8, // [ps, ss][reg, mem][min, max]
            SIMD_SSE_CMP = SIMD_SSE_MINMAX + 8, // [ps, ss][reg, mem][predicate]
            SIMD_SSE_SQRT = SIMD_SSE_CMP + 32, // [ps, ss][reg, mem]
            SIMD_SSE_RCP = SIMD_SSE_SQRT + 4, // [ps, ss][reg, mem][rcp, rsqrt]
            SIMD_CVTSS2SI = SIMD_SSE_RCP + 8, // [reg, mem][CVTSS2SI, CVTTSS2SI]
            SIMD_CVTSI2SS = SIMD_CVTSS2SI + 4, // [reg, mem]
            SIMD_MXCSR = SIMD_CVTSI2SS + 2, // LDMXCSR, STMXCSR
            SIMD_SFENCE = SIMD_MXCSR + 2,
            SIMD_COMISS, // [reg, mem][COMISS, UCOMISS]
            SIMD_PSHUFW = SIMD_COMISS + 4, // [reg, mem]
            SIMD_FORMS = SIMD_PSHUFW + 2
        };
        native_ci::instruction_template simd[SIMD_FORMS];
        static constexpr u8 SIMD_PROVES_GUARD = 1, SIMD_PROVES_ROUNDING = 2;
        static constexpr u8 LANDS_HOST_NZCV = 4;
        // An earlier cell of the basic block, x87 or SSE, tested CR0.TS and EM: neither is set.
        static constexpr u8 X87_PROVES_GUARD = 8;
        native_ci::instruction_template simd_warm[SIMD_FORMS], simd_hot[SIMD_FORMS];
        u8 simd_checks[SIMD_FORMS]{};
        native_ci::instruction_template suffix_sync[2], suffix_sync_dynamic[2];
        native_ci::instruction_template region_suffix_sync, region_suffix_sync_dynamic;
        native_ci::instruction_template suffix_gate[2], suffix_gate_exit[2];
        native_ci::instruction_template shadow_gate;
        native_ci::instruction_template aad;
        native_ci::instruction_template salc;
        native_ci::instruction_template xlat[2][2];
        // MOVS/CMPS/STOS/LODS/SCAS: [op][byte/word/dword][none/REP(E)/REPNE][address16]
        native_ci::instruction_template string_op[5][3][3][2][2];
        // IN/OUT: [out][DX port][byte/word/dword].
        native_ci::instruction_template port_io[2][2][3];
        // INS/OUTS: [OUTS][byte/word/dword][REP][address16]
        native_ci::instruction_template port_string[2][3][2][2][2][2];
        // SLDT/STR (u16 selector) and SMSW (CR0): [field 16/32][register write 16/32] and the
        // 16-bit memory store [a16][base][index][scale].
        native_ci::instruction_template system_store_reg[2][2];
        native_ci::instruction_template system_store_mem[2][2][2][2][4];
        // SGDT/SIDT and LGDT/LIDT: [a16][base][index][scale], loads also [o32].
        native_ci::instruction_template table_store[2][2][2][4];
        native_ci::instruction_template table_load[2][2][2][2][4];
        // RDTSC: [CR4.TSD test]
        native_ci::instruction_template rdtsc[2][3];
        native_ci::instruction_template rdtsc_dynamic[2]; // [CR4.TSD check]
        native_ci::instruction_template clts;
        // MOV CR2/DRn,r32.
        native_ci::instruction_template system_load_reg;
        native_ci::instruction_template system_service[3];
        native_ci::instruction_template system_service_ea[2][2][2][4];
        native_ci::instruction_template system_service_word[2][2][2][4];
        // LMSW: register or [a16][base][index][scale] word.
        native_ci::instruction_template lmsw_reg;
        native_ci::instruction_template lmsw_mem[2][2][2][4];
        // Far control: [plain / INTO], and FF /3 /5.
        native_ci::instruction_template far_control[2][2];
        native_ci::instruction_template fwait;
        native_ci::instruction_template system_service_constant;
        native_ci::instruction_template hypercall_head;
        native_ci::instruction_template far_indirect[2][2][2][2][2][4][2];
        native_ci::instruction_template push32_reg;
        native_ci::instruction_template push32_imm;
        native_ci::instruction_template pop32_reg;
        native_ci::instruction_template leave32;
        native_ci::instruction_template call32_rel;
        native_ci::instruction_template ret32;
        native_ci::instruction_template push16_reg;
        native_ci::instruction_template push16_imm;
        native_ci::instruction_template push_segment[2];
        native_ci::instruction_template pop16_reg;
        native_ci::instruction_template leave16;
        native_ci::instruction_template call16_rel;
        native_ci::instruction_template ret16;
        native_ci::instruction_template push_rm_mem[2][2][2][2][2][4];
        // [word/dword][address16][base][index][scale].
        native_ci::instruction_template pop_rm_mem[2][2][2][2][4];
        // FF /2 and /4, register or memory target.
        native_ci::instruction_template near_indirect_reg[2][2];
        native_ci::instruction_template near_indirect_mem[2][2][2][2][2][2][4];
        native_ci::instruction_template jump_rel;
        native_ci::instruction_template jcc[16];
        native_ci::instruction_template jcc_host[16][2];
        native_ci::instruction_template loop[4][2]; // E0-E3, address16
        native_ci::instruction_template loop_condition[4][2];
        // [destination 16-bit][address 16-bit][base][index][scale]
        native_ci::instruction_template lea[2][2][2][2][4];
        native_ci::instruction_template mov_load[3][2][2][2][2][2][4];
        native_ci::instruction_template mov_store[3][2][2][2][2][4];
        native_ci::instruction_template mov_store_imm[3][2][2][2][4];
        native_ci::instruction_template mov_segment_store[2][2][2][4];
        native_ci::instruction_template setcc_mem[16][2][2][2][4];
        native_ci::instruction_template xchg_mem[3][2][2][2][2][4];
        native_ci::instruction_template mov_extend_mem[2][2][2][2][2][2][2][4];
        std::string error;
        bool valid{};

        enum : u8 { FLAT_LIBRARY, SEGMENTED_LIBRARY, GENERAL_LIBRARY };
        explicit baseline_template_library(u8 segmentation = FLAT_LIBRARY) {
#if defined(__aarch64__)
            const bool segmented = segmentation != FLAT_LIBRARY;
            const bool general = segmentation == GENERAL_LIBRARY;
            const u8 ret = baseline_host_register(X86_JIT_HR_RET);
            const std::array<native_ci::recovery_site, 0> no_recovery{};
            enum : u8 { SEGMENT_OPERAND, SEGMENT_STACK, SEGMENT_DESTINATION, SEGMENT_WRITE };
            std::vector<std::pair<size_t, u8>> segment_checks;
            const std::vector<u32> *segment_words{};
            bool segment_rest{};
            bool segment_rep{};

            std::vector<u32> prefix_words;
            std::vector<native_ci::patch> prefix_patches;
            const auto prefix_word = [&](u32 word) {
                const size_t offset = prefix_words.size() * sizeof(u32);
                prefix_words.push_back(word);
                return offset;
            };
            const auto prefix_offset = [&](u32 word, u64 parameter, u8 scale) {
                const size_t offset = prefix_word(word);
                prefix_patches.push_back({.kind = native_ci::patch_kind::a64_uimm12,
                                          .offset = offset, .parameter_id = parameter,
                                          .scale_log2 = scale});
            };
            std::vector<u32> counter_words;
            std::vector<native_ci::patch> counter_patches;
            {
                static_assert(offsetof(native_block, upgrade_trigger) ==
                              offsetof(native_block, hotness) + 4);
                static_assert(state::UPGRADE_RING == 1u << 16);
                const auto constant = [&](u32 reg, u64 parameter) {
                    counter_patches.push_back({.kind = native_ci::patch_kind::constant64,
                        .offset = counter_words.size() * sizeof(u32),
                        .parameter_id = parameter, .reg = static_cast<u8>(reg)});
                    counter_words.insert(counter_words.end(), {
                        0xd2800000u | reg, 0xf2a00000u | reg, 0xf2c00000u | reg,
                        0xf2e00000u | reg});
                };
                constant(9, P_UPGRADE_COUNTER);
                counter_words.insert(counter_words.end(), {
                    0x29402d2au, // ldp w10,w11,[x9]
                    0x1100054au, // add w10,w10,#1
                    0xb900012au, // str w10,[x9]
                    0x6b0b015fu}); // cmp w10,w11
                const size_t skip = counter_words.size();
                counter_words.push_back(0x54000001u); // b.ne
                constant(11, P_UPGRADE_RING);
                counter_words.insert(counter_words.end(), {
                    0xf940016au, // ldr x10,[x11]
                    0x92403d50u, // and x16,x10,#0xffff
                    0x8b100d70u, // add x16,x11,x16,lsl #3
                    0xf9000609u, // str x9,[x16,#8]
                    0x9100054au, // add x10,x10,#1
                    0xf900016au}); // str x10,[x11]
                counter_words[skip] |= static_cast<u32>(counter_words.size() - skip) << 5;
            }
            const auto counted = [&](const std::vector<u32> &words,
                                     const std::vector<native_ci::patch> &patches,
                                     std::vector<u32> &out_words,
                                     std::vector<native_ci::patch> &out_patches) {
                out_words = counter_words;
                out_patches = counter_patches;
                const size_t shift = counter_words.size() * sizeof(u32);
                out_words.insert(out_words.end(), words.begin(), words.end());
                for (auto patch : patches) {
                    patch.offset += shift;
                    out_patches.push_back(patch);
                }
            };
            auto region_prefix_words = prefix_words;
            auto region_prefix_patches = prefix_patches;
            region_prefix_words.push_back(0xaa1403e8u); // mov x8,x20
#if defined(PC_CI_RUNTIME_PROFILES) || (defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG)
            region_prefix_words.push_back(0xaa1f03eeu); // mov x14,xzr
#endif
            const auto define_prefix = [&](native_ci::instruction_template &out,
                                           std::vector<u32> words,
                                           std::vector<native_ci::patch> patches) {
                const size_t tail = words.size() * sizeof(u32);
                words.push_back(0xd61f0000u | (ret << 5));
                patches.push_back({.kind = native_ci::patch_kind::terminal,
                                   .offset = tail, .reg = ret});
                return out.define_aarch64(words, patches, no_recovery, error);
            };
            std::vector<u32> counted_words;
            std::vector<native_ci::patch> counted_patches;
            if (!define_prefix(region_prefix, region_prefix_words, region_prefix_patches)) return;
            counted(region_prefix_words, region_prefix_patches, counted_words, counted_patches);
            if (!define_prefix(counted_region_prefix, counted_words, counted_patches)) return;
            counted(prefix_words, prefix_patches, counted_words, counted_patches);
            if (!define_prefix(counted_prefix, counted_words, counted_patches)) return;
            if (!define_prefix(prefix, prefix_words, prefix_patches)) return;

            const u8 budget = baseline_host_register(X86_JIT_HR_BUDGET);
            const auto clock_slot = [](std::vector<u32> &words,
                                       std::vector<native_ci::patch> &patches,
                                       u32 word, u64 parameter) {
                const size_t at = words.size() * sizeof(u32);
                words.push_back(word);
                patches.push_back({.kind = native_ci::patch_kind::a64_uimm12, .offset = at,
                                   .parameter_id = parameter, .scale_log2 = 3});
            };
            const auto append_publish_clock = [&](std::vector<u32> &words,
                                                  std::vector<native_ci::patch> &patches,
                                                  bool cycles, u32 prefix_reg = 31) {
                clock_slot(words, patches, 0xf940026au, P_DEADLINE); // ldr x10,[deadline]
                words.push_back(0x8b00014au | (u32{budget} << 16)); // add x10,x10,R
                clock_slot(words, patches, 0xf940026bu, P_MASTER); // ldr x11,[&master]
                words.push_back(0xf900016au); // str x10,[x11]
                if (!cycles) return;
                clock_slot(words, patches, 0xf940026bu, P_CLOCK_BIAS); // ldr x11,[bias]
                words.push_back(0x8b0b014au); // add x10,x10,x11
                if (prefix_reg != 31)
                    words.push_back(0x8b00014au | (prefix_reg << 16)); // add x10,x10,xP
                clock_slot(words, patches, 0xf900026au, P_CYCLES); // str x10,[cycles]
            };
            const auto append_boundary_cycles = [&](std::vector<u32> &words,
                                                    std::vector<native_ci::patch> &patches) {
                clock_slot(words, patches, 0xf940026au, P_DEADLINE);
                words.push_back(0x8b00014au | (u32{budget} << 16)); // add x10,x10,R
                clock_slot(words, patches, 0xf940026bu, P_CLOCK_BIAS);
                words.push_back(0x8b0b014au); // add x10,x10,x11
                clock_slot(words, patches, 0xf900026au, P_CYCLES);
            };
            const auto append_reload_budget = [&](std::vector<u32> &words,
                                                  std::vector<native_ci::patch> &patches) {
                clock_slot(words, patches, 0xf940026au, P_MASTER); // ldr x10,[&master]
                words.push_back(0xf940014au); // ldr x10,[x10]
                clock_slot(words, patches, 0xf940026bu, P_DEADLINE); // ldr x11,[deadline]
                words.push_back(0xcb0b0140u | budget); // sub R,x10,x11
            };
            const auto append_charge = [&](std::vector<u32> &words,
                                           std::vector<native_ci::patch> &patches,
                                           u64 parameter, bool large) {
                const size_t at = words.size() * sizeof(u32);
                if (!large) {
                    words.push_back(0x91000000u | (u32{budget} << 5) | budget); // add R,R,#sum
                    patches.push_back({.kind = native_ci::patch_kind::a64_uimm12,
                                       .offset = at, .parameter_id = parameter});
                    return;
                }
                words.insert(words.end(), {0xd2800009u, 0xf2a00009u, 0xf2c00009u, 0xf2e00009u});
                patches.push_back({.kind = native_ci::patch_kind::constant64, .offset = at,
                                   .parameter_id = parameter, .reg = 9});
                words.push_back(0x8b090000u | (u32{budget} << 5) | budget); // add R,R,x9
            };
            const auto append_forced_exit = [&](std::vector<u32> &words,
                                                std::vector<native_ci::patch> &patches) {
                append_boundary_cycles(words, patches);
                words.push_back(0x52800029u); // mov w9,#1
                const size_t vbe = words.size() * sizeof(u32);
                words.insert(words.end(), {0xd280000au, 0xf2a0000au, 0xf2c0000au, 0xf2e0000au});
                patches.push_back({.kind = native_ci::patch_kind::constant64, .offset = vbe,
                                   .parameter_id = P_VIRTUAL_END, .reg = 10});
                words.insert(words.end(), {0x8b0a026au, 0x39000149u}); // strb w9,[x19+vbe]
                clock_slot(words, patches, 0xf9400260u | ret, P_FORCED_BOUNDARY);
                words.push_back(0xd2800017u); // mov x23,#0
                const size_t tail = words.size() * sizeof(u32);
                words.push_back(0xd61f0000u | (ret << 5));
                patches.push_back({.kind = native_ci::patch_kind::terminal,
                                   .offset = tail, .reg = ret});
            };
            const auto append_dispatch = [&](std::vector<u32> &words,
                                             std::vector<native_ci::patch> &patches,
                                             bool synchronous) {
                const size_t test = words.size();
                words.push_back(0); // tbz R,#63,due / b due
                clock_slot(words, patches, 0xf940026au, P_APERTURE); // ldr x10,[aperture]
                words.insert(words.end(), {0xf8747949u, 0xd61f0120u}); // ldr x9,[x10,x20,lsl#3]; br x9
                const u32 delta = static_cast<u32>(words.size() - test);
                words[test] = synchronous ? 0x14000000u | delta
                                          : 0xb6f80000u | (delta << 5) | budget;
                append_forced_exit(words, patches);
            };
            const auto append_block_bytes = [&](std::vector<u32> &words,
                                                std::vector<native_ci::patch> &patches, u32 written) {
                if (written) return;
                const size_t bytes = words.size() * sizeof(u32);
                words.push_back(0x11000294u); // add w20,w20,#bytes
                patches.push_back({.kind = native_ci::patch_kind::a64_uimm12, .offset = bytes,
                                   .parameter_id = P_BLOCK_BYTES});
            };
            for (u32 written = 0; written < 2; ++written)
            for (u32 large = 0; large < 2; ++large) {
                std::vector<u32> words;
                std::vector<native_ci::patch> patches;
                append_block_bytes(words, patches, written);
                append_charge(words, patches, P_MODELED_SUM, large);
                append_dispatch(words, patches, false);
                if (!suffix[written][large].define_aarch64(words, patches, no_recovery, error)) return;
            }
            const auto append_dynamic_dispatch = [&](std::vector<u32> &words,
                                                    std::vector<native_ci::patch> &patches) {
                clock_slot(words, patches, 0xf940026au, P_APERTURE); // ldr x10,[aperture]
                words.push_back(0xf8747949u); // ldr x9,[x10,x20,lsl#3]
                const size_t tail = words.size() * sizeof(u32);
                words.push_back(0xd61f0120u); // br x9
                patches.push_back({.kind = native_ci::patch_kind::terminal,
                                   .offset = tail, .reg = 9});
            };
            for (u32 written = 0; written < 2; ++written)
            for (u32 large = 0; large < 2; ++large) {
                std::vector<u32> words;
                std::vector<native_ci::patch> patches;
                append_block_bytes(words, patches, written);
                append_charge(words, patches, P_MODELED_SUM, large);
                append_dynamic_dispatch(words, patches);
                if (!suffix_dynamic[written][large].define_aarch64(words, patches, no_recovery, error))
                    return;
            }
            {
                std::vector<u32> words;
                std::vector<native_ci::patch> patches;
                append_dynamic_dispatch(words, patches);
                if (!region_suffix_dynamic.define_aarch64(words, patches, no_recovery, error)) return;
            }
            for (u32 written = 0; written < 2; ++written)
            for (u32 variant = 0; variant < 3; ++variant)
            for (u32 large = 0; large < 2; ++large) {
                const bool checkpoint = variant != 0, uncapped = variant == 2;
                std::vector<u32> words;
                std::vector<native_ci::patch> patches;
                const auto constant = [&](u64 parameter, u32 reg) {
                    const size_t at = words.size() * sizeof(u32);
                    words.insert(words.end(), {0xd2800000u | reg, 0xf2a00000u | reg,
                                               0xf2c00000u | reg, 0xf2e00000u | reg});
                    patches.push_back({.kind = native_ci::patch_kind::constant64, .offset = at,
                                       .parameter_id = parameter, .reg = static_cast<u8>(reg)});
                };
                append_block_bytes(words, patches, written);
                append_charge(words, patches, P_MODELED_SUM, large);
                constant(P_LOOP_CS_BASE, 9);
                words.insert(words.end(), {0x8b090269u, 0xb9400129u, // add x9,x19,x9; ldr w9,[x9]
                                           0x0b140129u}); // add w9,w9,w20
                constant(P_LOOP_LINEAR, 10);
                words.push_back(0x6b0a013fu); // cmp w9,w10
                const size_t to_dispatch = words.size();
                words.push_back(0); // b.ne dispatch
                if (checkpoint) words.push_back(0xf81f827fu); // stur xzr,[x19,#-8]
                const size_t to_due = words.size();
                words.push_back(0); // tbz R,#63,dispatch
                const size_t back = words.size() * sizeof(u32);
                words.push_back(0x14000000u); // b entry
                const u32 dispatch = static_cast<u32>(words.size());
                words[to_dispatch] = 0x54000001u | ((dispatch - to_dispatch) << 5);
                words[to_due] = 0xb6f80000u | ((dispatch - to_due) << 5) | budget;
                if (uncapped) append_dynamic_dispatch(words, patches);
                else append_dispatch(words, patches, false);
                auto &target = uncapped ? suffix_loop_dynamic[written][large]
                                        : suffix_loop[written][checkpoint][large];
                if (!target.define_aarch64(words, patches, no_recovery, error)) return;
                (uncapped ? suffix_loop_dynamic_back[written][large]
                          : suffix_loop_back[written][checkpoint][large]) = back;
            }
            for (u32 cycle = 0; cycle < 2; ++cycle)
            for (u32 dynamic = 0; dynamic < 2; ++dynamic)
            for (u32 large = 0; large < 2; ++large) {
                std::vector<u32> words;
                std::vector<native_ci::patch> patches;
                const auto constant = [&](u64 parameter, u32 reg) {
                    const size_t at = words.size() * sizeof(u32);
                    words.insert(words.end(), {0xd2800000u | reg, 0xf2a00000u | reg,
                                               0xf2c00000u | reg, 0xf2e00000u | reg});
                    patches.push_back({.kind = native_ci::patch_kind::constant64, .offset = at,
                                       .parameter_id = parameter, .reg = static_cast<u8>(reg)});
                };
                const auto field = [&](u32 word, u64 parameter, u8 scale) {
                    const size_t at = words.size() * sizeof(u32);
                    words.push_back(word);
                    patches.push_back({.kind = native_ci::patch_kind::a64_uimm12, .offset = at,
                                       .parameter_id = parameter, .scale_log2 = scale});
                };
                const auto add_sum = [&](u32 reg) {
                    if (!large) {
                        const size_t at = words.size() * sizeof(u32);
                        words.push_back(0x91000000u | (reg << 5) | reg); // add xR,xR,#sum
                        patches.push_back({.kind = native_ci::patch_kind::a64_uimm12,
                                           .offset = at, .parameter_id = P_MODELED_SUM});
                        return;
                    }
                    constant(P_MODELED_SUM, 11);
                    words.push_back(0x8b0b0000u | (reg << 5) | reg); // add xR,xR,x11
                };
                const size_t bytes = words.size() * sizeof(u32);
                words.push_back(0x11000294u); // add w20,w20,#bytes
                patches.push_back({.kind = native_ci::patch_kind::a64_uimm12, .offset = bytes,
                                   .parameter_id = P_BLOCK_BYTES});
                append_charge(words, patches, P_MODELED_SUM, large);
                if (dynamic && !cycle) {
                    field(0xf940026au, P_WAIT_LOOP_CYCLES, 3); // ldr x10,[wait_loop_cycles]
                    add_sum(10);
                    field(0xf900026au, P_WAIT_LOOP_CYCLES, 3); // str x10,[wait_loop_cycles]
                }
                constant(P_LOOP_CS_BASE, 9);
                words.insert(words.end(), {0x8b090269u, 0xb9400129u, // add x9,x19,x9; ldr w9,[x9]
                                           0x0b140129u}); // add w9,w9,w20
                constant(P_LOOP_LINEAR, 10);
                words.push_back(0x6b0a013fu); // cmp w9,w10
                std::vector<size_t> to_dispatch{words.size()};
                words.push_back(0); // b.ne dispatch
                if (cycle) {
                    field(0xb940026au, P_WAIT_CYCLE_FROM, 2); // ldr w10,[wait_cycle_from]
                    words.push_back(0x6b14015fu); // cmp w10,w20
                    const size_t to_mark = words.size();
                    words.push_back(0); // b.ne mark
                    field(0xf940026au, P_WAIT_CYCLE_BUDGET, 3); // ldr x10,[wait_cycle_budget]
                    add_sum(10);
                    words.push_back(0xeb00015fu | (u32{budget} << 16)); // cmp x10,R
                    const size_t to_marked = words.size();
                    words.push_back(0); // b.eq marked
                    words[to_mark] = 0x54000001u | (static_cast<u32>(words.size() - to_mark) << 5);
                    constant(P_WAIT_DELTA, 11);
                    words.push_back(0x4b0b0289u); // sub w9,w20,w11
                    field(0xb9000269u, P_WAIT_CYCLE_FROM, 2); // str w9,[wait_cycle_from]
                    field(0xf9000260u | budget, P_WAIT_CYCLE_BUDGET, 3); // str R,[wait_cycle_budget]
                    to_dispatch.push_back(words.size());
                    words.push_back(0x14000000u); // b dispatch
                    words[to_marked] = 0x54000000u | (static_cast<u32>(words.size() - to_marked) << 5);
                    field(0xb900027fu, P_WAIT_CYCLE_FROM, 2); // str wzr,[wait_cycle_from]
                }
                size_t to_forced = SIZE_MAX;
                if (dynamic) {
                    const size_t park = words.size() * sizeof(u32);
                    words.push_back(0x52800009u); // mov w9,#park
                    patches.push_back({.kind = native_ci::patch_kind::a64_imm16, .offset = park,
                                       .parameter_id = P_WAIT_PARK});
                    field(0x39000269u, P_WAIT_PARKED, 0); // strb w9,[wait_parked]
                    to_forced = words.size();
                    words.push_back(0x14000000u); // b forced exit
                } else {
                    to_dispatch.push_back(words.size());
                    words.push_back(0); // tbz R,#63,dispatch
                    constant(P_WAIT_COST, 10);
                    words.push_back(0xcb0003e9u | (u32{budget} << 16)); // neg x9,R
                    words.push_back(cycle ? 0xd1000529u : 0x8b0a0129u); // sub x9,x9,#1 / add x9,x9,x10
                    if (!cycle) words.push_back(0xd1000529u); // sub x9,x9,#1
                    words.insert(words.end(), {0x9aca092bu, 0x9b0a7d69u}); // udiv x11,x9,x10; mul x9,x11,x10
                    words.push_back(0x8b090000u | (u32{budget} << 5) | budget); // add R,R,x9
                    field(0xf940026au, P_WAIT_IDLE_TICKS, 3); // ldr x10,[wait_idle_ticks]
                    words.push_back(0x8b09014au); // add x10,x10,x9
                    field(0xf900026au, P_WAIT_IDLE_TICKS, 3);
                    field(0xf940026au, P_WAIT_IDLES, 3); // ldr x10,[wait_idles]
                    words.push_back(0x9100054au); // add x10,x10,#1
                    field(0xf900026au, P_WAIT_IDLES, 3);
                }
                const u32 dispatch = static_cast<u32>(words.size());
                for (const size_t at : to_dispatch) {
                    const u32 delta = dispatch - static_cast<u32>(at);
                    words[at] = words[at] == 0x14000000u ? 0x14000000u | delta
                              : at == to_dispatch.front()      ? 0x54000001u | (delta << 5)
                              : 0xb6f80000u | (delta << 5) | budget;
                }
                if (dynamic) {
                    clock_slot(words, patches, 0xf940026au, P_APERTURE); // ldr x10,[aperture]
                    words.insert(words.end(), {0xf8747949u, 0xd61f0120u}); // ldr x9,[x10,x20,lsl#3]; br x9
                    words[to_forced] = 0x14000000u | static_cast<u32>(words.size() - to_forced);
                    append_forced_exit(words, patches);
                } else {
                    append_dispatch(words, patches, false);
                }
                if (!(cycle ? suffix_wait_cycle : suffix_wait_loop)[dynamic][large].define_aarch64(
                        words, patches, no_recovery, error))
                    return;
            }
            {
                std::vector<u32> words;
                std::vector<native_ci::patch> patches;
                append_dispatch(words, patches, false);
                if (!region_suffix.define_aarch64(words, patches, no_recovery, error)) return;
            }

#include "baseline_register_move_templates.inc"

            const auto a64_rr = [](u32 base, u32 rd, u32 rn, u32 rm,
                                   u32 shift = 0) {
                return base | (rm << 16) | (shift << 10) | (rn << 5) | rd;
            };
            const auto a64_ubfx_w = [](u32 rd, u32 rn, u32 lsb, u32 width) {
                return 0x53000000u | (lsb << 16) |
                    ((lsb + width - 1) << 10) | (rn << 5) | rd;
            };
            const auto a64_ubfx_x = [](u32 rd, u32 rn, u32 lsb, u32 width) {
                return 0xd3400000u | (lsb << 16) |
                    ((lsb + width - 1) << 10) | (rn << 5) | rd;
            };
            // `operation` is the group-1 index, 8 is TEST. C is x86's borrow for subtracts;
            // INC/DEC keep CF.
            const auto append_scalar_flags = [&](
                    std::vector<u32> &words, u32 operation, u32 bits,
                    bool result = false, bool keep_cf = false) {
                const size_t first_visible = words.size() * sizeof(u32);
                const bool subtract = operation == 3 || operation == 5 || operation == 7;
                const bool carry = operation == 2 || operation == 3;
                const bool logical = !carry && !subtract && operation != 0;
                const u32 shift = 32 - bits;
                const u32 out = result ? 11 : 31;
                if (logical) {
                    if (result) {
                        const u32 base = operation == 1 ? 0x2a000000u
                                       : operation == 6            ? 0x4a000000u
                                       : bits == 32                ? 0x6a000000u : 0x0a000000u;
                        words.push_back(a64_rr(base, 11, 9, 10));
                    }
                    if (!result || bits != 32 || (operation != 4 && operation != 8))
                        words.push_back(bits == 32
                            ? a64_rr(0x6a000000u, 31, 11, 11) // tst w11,w11
                            : a64_rr(0x2b000000u, 31, 31, 11, shift)); // cmn wzr,w11,lsl #shift
                } else {
                    // ADDS, SUBS, ADCS, SBCS
                    const u32 base = carry ? (subtract ? 0x7a000000u : 0x3a000000u)
                                           : (subtract ? 0x6b000000u : 0x2b000000u);
                    if (carry) {
                        if (subtract) {
                            words.push_back(0x520300ccu); // eor w12,w6,#C: the host carries "no borrow"
                            words.push_back(0xd51b420cu); // msr nzcv,x12
                        } else {
                            words.push_back(0xd51b4206u); // msr nzcv,x6
                        }
                    }
                    if (bits == 32) {
                        words.push_back(a64_rr(base, out, 9, 10));
                    } else {
                        words.push_back(a64_rr(0x2a000000u, 30, 31, 9, shift)); // lsl w30,w9,#shift
                        if (carry) {
                            if (!subtract) // orr w30,w30,#(1 << shift) - 1
                                words.push_back(0x32000000u | ((shift - 1) << 10) | (30u << 5) | 30u);
                            words.push_back(a64_rr(0x2a000000u, 12, 31, 10, shift)); // lsl w12,w10,#shift
                            words.push_back(a64_rr(base, result ? 30 : 31, 30, 12));
                        } else {
                            words.push_back(a64_rr(base, result ? 30 : 31, 30, 10, shift));
                        }
                        if (result) words.push_back(a64_ubfx_w(11, 30, shift, bits));
                    }
                }
                if (logical) {
                    words.push_back(a64_ubfx_w(12, 11, 0, 8));
                } else {
                    words.push_back(a64_rr(0x4a000000u, 30, 9, 10));
                    words.push_back(a64_rr(0x4a000000u, 30, 30, 11));
                    words.push_back(a64_ubfx_w(12, 11, 0, 8));
                    words.push_back(a64_ubfx_w(30, 30, 4, 1));
                    words.push_back(a64_rr(0x2a000000u, 12, 12, 30, 8));
                }
                if (keep_cf) words.push_back(a64_ubfx_w(30, 6, 29, 1));
                words.push_back(0xd53b4206u); // mrs x6,nzcv
                if (keep_cf)
                    words.push_back(0x330303c6u); // bfi w6,w30,#29,#1
                else if (subtract)
                    words.push_back(0x520300c6u); // eor w6,w6,#C
                if (carry && bits != 32) {
                    words.push_back(0x7100017fu); // cmp w11,#0
                    words.push_back(0x1a9f17feu); // cset w30,eq
                    words.push_back(0x330203c6u); // bfi w6,w30,#30,#1
                }
                return first_visible;
            };
#include "baseline_register_alu_templates.inc"


            const auto append_exception_arm = [&](
                    std::vector<u32> &words, std::vector<native_ci::patch> &patches,
                    bool region, u64 helper_parameter = P_EXC_HELPER, bool rep = false) {
                for (u32 n = 0; n < 8; ++n) {
                    const size_t at = words.size() * sizeof(u32);
                    words.push_back(0xb9000260u);
                    patches.push_back({.kind = native_ci::patch_kind::a64_rd,
                        .offset = at, .parameter_id = P_EXC_GPR_OFFSET + n});
                    patches.push_back({.kind = native_ci::patch_kind::a64_uimm12,
                        .offset = at, .parameter_id = P_EXC_GPR_OFFSET + n + 16,
                        .scale_log2 = 2});
                }
                const size_t nzcv = words.size() * sizeof(u32);
                words.push_back(0xb9000266u); // str w6,[x19,#NZCV]
                patches.push_back({.kind = native_ci::patch_kind::a64_uimm12,
                    .offset = nzcv, .parameter_id = P_EXC_NZCV, .scale_log2 = 2});
                const size_t pa = words.size() * sizeof(u32);
                words.push_back(0x7900026cu); // strh w12,[x19,#PA]
                patches.push_back({.kind = native_ci::patch_kind::a64_uimm12,
                    .offset = pa, .parameter_id = P_EXC_PA, .scale_log2 = 1});
                const size_t live = words.size() * sizeof(u32);
                words.insert(words.end(), {
                    0xd2800009u, 0xf2a00009u, 0xf2c00009u, 0xf2e00009u});
                patches.push_back({.kind = native_ci::patch_kind::constant64,
                    .offset = live, .parameter_id = P_EXC_PINS_LIVE, .reg = 9});
                words.push_back(0x8b090269u); // add x9,x19,x9
                words.push_back(0x3900013fu); // strb wzr,[x9]
                const auto constant = [&](u32 reg, u64 parameter) {
                    const size_t at = words.size() * sizeof(u32);
                    words.insert(words.end(), {
                        0xd2800000u | reg, 0xf2a00000u | reg,
                        0xf2c00000u | reg, 0xf2e00000u | reg});
                    patches.push_back({.kind = native_ci::patch_kind::constant64,
                        .offset = at, .parameter_id = parameter,
                        .reg = static_cast<u8>(reg)});
                };
                constant(2, P_EXC_PREFIX);
                if (rep) words.push_back(0xcb0001a2u | (u32{budget} << 16)); // sub x2,x13,R
                append_publish_clock(words, patches, true, 2);
                words.push_back(0xaa1303e0u); // mov x0,x19
                constant(1, P_EXC_CELL);
                constant(3, P_EXC_GUEST_EIP);
                patches.push_back({.kind = native_ci::patch_kind::a64_rn,
                    .offset = words.size() * sizeof(u32), .parameter_id = P_EIP_BASE,
                    .initial_bits = 20});
                words.push_back(0x0b030283u); // add w3,wBase,w3
                constant(9, helper_parameter);
                words.push_back(0xd61f0120u); // br x9
            };
            const auto define_outlined = [&](native_ci::instruction_template &out,
                    std::vector<u32> &words, std::vector<native_ci::patch> &patches,
                    std::span<const native_ci::recovery_site> recovery,
                    const outlined_code &cold,
                    native_ci::fault_order order = native_ci::fault_order::atomic_instruction) {
                const size_t hot = words.size() * sizeof(u32);
                outlined_code arms;
                const outlined_code *outlined = &cold;
                if (!segment_checks.empty()) {
                    // The operand's #GP/#SS, the stack's #SS, a string destination's #GP.
                    if (segment_words != &words) {
                        error = "Segment check defined with another template";
                        return false;
                    }
                    arms = cold;
                    for (const u8 which : {SEGMENT_OPERAND, SEGMENT_STACK, SEGMENT_DESTINATION,
                                           SEGMENT_WRITE}) {
                        const size_t arm = arms.words.size();
                        bool used = false;
                        for (const auto &[check, kind] : segment_checks)
                            if (kind == which) {
                                arms.enter(check, arm);
                                used = true;
                            }
                        if (used)
                            append_exception_arm(arms.words, arms.patches, false,
                                which == SEGMENT_STACK             ? P_SS_FAULT
                                : which == SEGMENT_DESTINATION ? P_ES_FAULT
                                : which == SEGMENT_WRITE       ? P_WR_FAULT : P_SEG_FAULT,
                                segment_rep);
                    }
                    segment_checks.clear();
                    segment_words = nullptr;
                    outlined = &arms;
                }
                words.insert(words.end(), outlined->words.begin(), outlined->words.end());
                for (auto patch : outlined->patches) {
                    patch.offset += hot;
                    patches.push_back(patch);
                }
                for (const auto &link : outlined->links)
                    patches.push_back({.kind = native_ci::patch_kind::cold_link,
                        .offset = (link.source_cold ? hot : 0) + link.source * sizeof(u32),
                        .initial_bits = (link.target_cold ? hot : 0) + link.target * sizeof(u32),
                        .reg = static_cast<u8>(link.target_cold)});
                return out.define_aarch64(words, patches, recovery, error, order,
                                          outlined->words.empty() ? SIZE_MAX : hot);
            };
            const auto define_memory = [&](native_ci::instruction_template &out,
                    std::vector<u32> &words, std::vector<native_ci::patch> &patches,
                    std::span<const native_ci::recovery_site> recovery,
                    native_ci::fault_order order = native_ci::fault_order::atomic_instruction) {
                return define_outlined(out, words, patches, recovery, outlined_code{}, order);
            };
            using emit_hook = std::function<void(std::vector<u32> &,
                                                 std::vector<native_ci::patch> &)>;
            const auto append_service_call = [&](std::vector<u32> &words,
                                                 std::vector<native_ci::patch> &patches,
                                                 bool cycles = false,
                                                 const emit_hook &arguments = {},
                                                 const emit_hook &result = {},
                                                 u64 service = P_SERVICE) {
                const auto bank = [&](u32 base_word) {
                    for (u32 n = 0; n < 8; ++n) {
                        const size_t at = words.size() * sizeof(u32);
                        words.push_back(base_word);
                        patches.push_back({.kind = native_ci::patch_kind::a64_rd,
                            .offset = at, .parameter_id = P_EXC_GPR_OFFSET + n});
                        patches.push_back({.kind = native_ci::patch_kind::a64_uimm12,
                            .offset = at, .parameter_id = P_EXC_GPR_OFFSET + n + 16,
                            .scale_log2 = 2});
                    }
                };
                const auto flag_word = [&](u32 word, u64 parameter, u8 scale) {
                    const size_t at = words.size() * sizeof(u32);
                    words.push_back(word);
                    patches.push_back({.kind = native_ci::patch_kind::a64_uimm12,
                        .offset = at, .parameter_id = parameter, .scale_log2 = scale});
                };
                const auto constant = [&](u32 reg, u64 parameter) {
                    const size_t at = words.size() * sizeof(u32);
                    words.insert(words.end(), {
                        0xd2800000u | reg, 0xf2a00000u | reg,
                        0xf2c00000u | reg, 0xf2e00000u | reg});
                    patches.push_back({.kind = native_ci::patch_kind::constant64,
                        .offset = at, .parameter_id = parameter,
                        .reg = static_cast<u8>(reg)});
                };
                bank(0xb9000260u); // str wG,[x19,#reg]
                flag_word(0xb9000266u, P_EXC_NZCV, 2); // str w6,[x19,#NZCV]
                flag_word(0x7900026cu, P_EXC_PA, 1); // strh w12,[x19,#PA]
                constant(9, P_EXC_PINS_LIVE);
                words.insert(words.end(), {
                    0x8b090269u, // add x9,x19,x9
                    0x3900013fu, // strb wzr,[x9]
                    0xa9bc37e8u, // stp x8,x13,[sp,#-64]!
                    0xa9013feeu, // stp x14,x15,[sp,#16]
                    0xa90247f0u, // stp x16,x17,[sp,#32]
                    0xf9001bfeu}); // str x30,[sp,#48]
                if (cycles) constant(2, P_EXC_PREFIX);
                append_publish_clock(words, patches, cycles, cycles ? 2 : 31);
                words.push_back(0xaa1303e0u); // mov x0,x19
                if (arguments) arguments(words, patches);
                constant(9, service);
                words.push_back(0xd63f0120u); // blr x9
                if (result) result(words, patches);
                words.insert(words.end(), {
                    0xf9401bfeu, // ldr x30,[sp,#48]
                    0xa94247f0u, // ldp x16,x17,[sp,#32]
                    0xa9413feeu, // ldp x14,x15,[sp,#16]
                    0xa8c437e8u, // ldp x8,x13,[sp],#64
                    0x52800029u}); // mov w9,#1
                constant(10, P_EXC_PINS_LIVE);
                words.insert(words.end(), {0x8b0a026au, 0x39000149u}); // strb w9,[x19+live]
                bank(0xb9400260u); // ldr wG,[x19,#reg]
                flag_word(0xb9400266u, P_EXC_NZCV, 2);
                flag_word(0x7940026cu, P_EXC_PA, 1);
                append_reload_budget(words, patches);
            };
            const auto set_internal_cb = [](std::vector<u32> &words, size_t at,
                                            size_t target, u32 rt,
                                            bool nonzero) {
                const i64 delta = static_cast<i64>(target) - static_cast<i64>(at);
                assert(delta >= -(i64{1} << 18) && delta < (i64{1} << 18));
                words[at] = (nonzero ? 0x35000000u : 0x34000000u) |
                    ((static_cast<u32>(delta) & 0x7ffffu) << 5) | rt;
            };
            const auto set_internal_b = [](std::vector<u32> &words, size_t at,
                                           size_t target) {
                const i64 delta = static_cast<i64>(target) - static_cast<i64>(at);
                assert(delta >= -(i64{1} << 25) && delta < (i64{1} << 25));
                words[at] = 0x14000000u |
                    (static_cast<u32>(delta) & 0x03ffffffu);
            };
            // #GP after a cell whose successor starts beyond CS's limit, with EIP past the cell.
            const auto append_post_fetch_fault = [&](std::vector<u32> &words,
                                                     std::vector<native_ci::patch> &patches) {
                append_service_call(words, patches, true,
                    [&](std::vector<u32> &w, std::vector<native_ci::patch> &p) {
                        const auto constant = [&](u32 reg, u64 parameter) {
                            p.push_back({.kind = native_ci::patch_kind::constant64,
                                         .offset = w.size() * sizeof(u32),
                                         .parameter_id = parameter,
                                         .reg = static_cast<u8>(reg)});
                            w.insert(w.end(), {0xd2800000u | reg, 0xf2a00000u | reg,
                                               0xf2c00000u | reg, 0xf2e00000u | reg});
                        };
                        constant(1, P_EXC_CELL);
                        constant(3, P_FETCH_NEXT);
                        p.push_back({.kind = native_ci::patch_kind::a64_rn,
                                     .offset = w.size() * sizeof(u32),
                                     .parameter_id = P_EIP_BASE, .initial_bits = 20});
                        w.push_back(0x0b030283u); // add w3,wBase,w3
                        w.push_back(0x12003c63u); // and w3,w3,#0xffff
                    });
                const size_t mask = words.size() * sizeof(u32);
                words.push_back(0xf9400276u); // ldr x22,[x19,#nsm]
                patches.push_back({.kind = native_ci::patch_kind::a64_rd, .offset = mask,
                                   .parameter_id = P_MASK_REG, .initial_bits = 22});
                patches.push_back({.kind = native_ci::patch_kind::a64_uimm12, .offset = mask,
                                   .parameter_id = P_MASK_WORD, .scale_log2 = 3});
                patches.push_back({.kind = native_ci::patch_kind::a64_uimm12,
                                   .offset = words.size() * sizeof(u32),
                                   .parameter_id = P_EIP, .scale_log2 = 2});
                words.push_back(0xb9400274u); // ldr w20,[x19,#eip]
                append_charge(words, patches, P_GATE_CYCLES, true);
                append_forced_exit(words, patches);
                patches.pop_back();
            };

            // The new EIP against CS's limit, before anything commits: #GP.
            const auto append_target_check = [&](std::vector<u32> &words,
                                                  std::vector<native_ci::patch> &patches,
                                                  outlined_code &cold, u32 reg, size_t &arm) {
                patches.push_back({.kind = native_ci::patch_kind::a64_uimm12,
                                   .offset = words.size() * sizeof(u32),
                                   .parameter_id = P_CS_LIMIT, .scale_log2 = 2});
                words.push_back(0xb9400270u); // ldr w16,[x19,#cs_limit]
                words.push_back(0x6b10001fu | (reg << 5)); // cmp wR,w16
                if (arm == SIZE_MAX) {
                    arm = cold.words.size();
                    append_exception_arm(cold.words, cold.patches, false);
                }
                cold.enter(words.size(), arm);
                words.push_back(0x54000008u); // b.hi #GP
            };
            const auto append_fall_check = [&](std::vector<u32> &words,
                                               std::vector<native_ci::patch> &patches,
                                               outlined_code &cold) {
                patches.push_back({.kind = native_ci::patch_kind::a64_uimm12,
                                   .offset = words.size() * sizeof(u32),
                                   .parameter_id = P_CS_LIMIT, .scale_log2 = 2});
                words.push_back(0xb9400270u); // ldr w16,[x19,#cs_limit]
                words.push_back(0xeb10013fu); // cmp x9,x16
                const size_t beyond = cold.words.size();
                cold.enter(words.size(), beyond);
                words.push_back(0x54000008u); // b.hi beyond
                const size_t resume = words.size();
                cold.patches.push_back({.kind = native_ci::patch_kind::a64_uimm12,
                                        .offset = cold.words.size() * sizeof(u32),
                                        .parameter_id = P_CS_WRAP, .initial_bits = 0xfff});
                cold.words.push_back(0xf17ffd3fu); // cmp x9,#0xfff,lsl #12
                cold.links.push_back({cold.words.size(), true, resume, false});
                cold.words.push_back(0x54000002u); // b.hs resume
                append_post_fetch_fault(cold.words, cold.patches);
            };
            // The target is wrapped to the operand size.
            const auto relative_target = [&](std::vector<u32> &words,
                                             std::vector<native_ci::patch> &patches,
                                             u32 reg, bool wrap) {
                patches.push_back({.kind = native_ci::patch_kind::a64_rn,
                                   .offset = words.size() * sizeof(u32),
                                   .parameter_id = P_EIP_BASE, .initial_bits = 20});
                words.push_back(0x0b000280u | (reg << 16) | reg); // add wR,wBase,wR
                if (!wrap) return;
                patches.push_back({.kind = native_ci::patch_kind::a64_uimm12,
                                   .offset = words.size() * sizeof(u32),
                                   .parameter_id = P_BRANCH_WIDTH, .initial_bits = 31});
                words.push_back(0x53007c00u | (reg << 5) | reg); // ubfm wR,wR,#0,#31|#15
            };
#include "baseline_control_templates.inc"

            // Expand-down fails unless the first byte is above the limit, its top then 4G-1 or
            // 64K-1 by D/B; expand-up fails past the limit. A `write` fails, #GP, on a segment
            // that is not writable. The arm raises #GP, or #SS for SS.
            const auto append_segment_check = [&](std::vector<u32> &words,
                                                  std::vector<native_ci::patch> &patches,
                                                  u32 end, u32 into, u32 access_bytes,
                                                  u32 operand_bytes, u8 kind,
                                                  bool write = false) {
                if (!segment_checks.empty() &&
                    (segment_words != &words ||
                     segment_checks.back().first + 1 >= words.size() ||
                     (words[segment_checks.back().first] != 0x54000008u &&
                      words[segment_checks.back().first] != 0x3500001eu &&
                      words[segment_checks.back().first] != 0x3400000au))) {
                    error = "Segment check crossed a template boundary";
                    return;
                }
                const u64 limit = kind == SEGMENT_STACK ? P_SS_LIMIT
                    : kind == SEGMENT_DESTINATION       ? P_ES_LIMIT : P_SEG_LIMIT;
                const u64 base = kind == SEGMENT_STACK ? P_SS_BASE
                    : kind == SEGMENT_DESTINATION      ? P_ES_BASE : P_SEG_BASE;
                const u64 compare = kind == SEGMENT_STACK ? P_SS_COMPARE
                    : kind == SEGMENT_DESTINATION         ? P_ES_COMPARE : P_SEG_COMPARE;
                const u64 condition = kind == SEGMENT_STACK ? P_SS_CONDITION
                    : kind == SEGMENT_DESTINATION           ? P_ES_CONDITION : P_SEG_CONDITION;
                const auto offset = [&](u32 word, u64 parameter) {
                    const size_t at = words.size() * sizeof(u32);
                    words.push_back(word);
                    patches.push_back({.kind = native_ci::patch_kind::a64_uimm12,
                                       .offset = at, .parameter_id = parameter,
                                       .scale_log2 = 2});
                };
                const auto test = [&](u32 bytes) {
                    words.push_back(0x91000120u | ((bytes - 1) << 10) | end); // add xE,x9,#n-1
                    const size_t at = words.size() * sizeof(u32);
                    words.push_back(0xeb0a001fu | (end << 5)); // cmp xE|x9,x10
                    patches.push_back({.kind = native_ci::patch_kind::a64_rn,
                                       .offset = at, .parameter_id = compare,
                                       .initial_bits = end});
                };
                const auto condition_patch = [&] {
                    patches.push_back({.kind = native_ci::patch_kind::a64_rd,
                                       .offset = words.size() * sizeof(u32),
                                       .parameter_id = condition, .initial_bits = 8});
                };
                segment_words = &words;
                if (general) {
                    const u64 valid = kind == SEGMENT_STACK ? P_SS_VALID
                        : kind == SEGMENT_DESTINATION       ? P_ES_VALID : P_SEG_VALID;
                    const u64 ed = kind == SEGMENT_STACK ? P_SS_ED
                        : kind == SEGMENT_DESTINATION    ? P_ES_ED : P_SEG_ED;
                    const u64 db = kind == SEGMENT_STACK ? P_SS_DB
                        : kind == SEGMENT_DESTINATION    ? P_ES_DB : P_SEG_DB;
                    const auto field_byte = [&](u64 parameter) { // ldrb w10,[x19,#f]
                        const size_t at = words.size() * sizeof(u32);
                        words.push_back(0x3940026au);
                        patches.push_back({.kind = native_ci::patch_kind::a64_uimm12,
                                           .offset = at, .parameter_id = parameter});
                    };
                    field_byte(valid);
                    segment_checks.push_back({words.size(), kind});
                    words.push_back(0x3400000au); // cbz w10,arm
                    field_byte(ed);
                    const size_t expand_up = words.size();
                    words.push_back(0x3400000au); // cbz w10,up
                    offset(0xb940026au, limit); // ldr w10,[x19,#limit]
                    words.push_back(0xeb0a013fu); // cmp x9,x10
                    segment_checks.push_back({words.size(), kind});
                    words.push_back(0x54000009u); // b.ls arm
                    field_byte(db);
                    words.push_back(0x4b0a03eau); // neg w10,w10
                    words.push_back(0x32003d4au); // orr w10,w10,#0xffff
                    const size_t join = words.size();
                    words.push_back(0x14000000u); // b test
                    words[expand_up] |= static_cast<u32>(words.size() - expand_up) << 5;
                    offset(0xb940026au, limit); // up: ldr w10,[limit]
                    words[join] |= static_cast<u32>(words.size() - join);
                } else {
                    offset(0xb940026au, limit); // ldr w10,[x19,#limit]
                }
                test(access_bytes); // test:
                segment_checks.push_back({words.size(), kind});
                condition_patch();
                words.push_back(0x54000008u); // b.hi|b.ls arm
                segment_rest = operand_bytes > access_bytes;
                if (segment_rest) {
                    test(operand_bytes);
                    words.push_back(0x5280003eu); // mov w30,#1
                    condition_patch();
                    words.push_back(0x54000048u); // b.hi|b.ls keep
                    words.push_back(0x5280001eu); // mov w30,#0
                }
                if (general && write) {
                    const size_t at = words.size() * sizeof(u32);
                    words.push_back(0x3940026au); // ldrb w10,[x19,#wr]
                    patches.push_back({.kind = native_ci::patch_kind::a64_uimm12, .offset = at,
                        .parameter_id = kind == SEGMENT_STACK ? P_SS_WR
                            : kind == SEGMENT_DESTINATION ? P_ES_WR : P_SEG_WR});
                    segment_checks.push_back({words.size(), SEGMENT_WRITE});
                    words.push_back(0x3400000au); // cbz w10,arm
                }
                offset(0xb940026au, base); // ldr w10,[x19,#base]
                words.push_back(0x0b0a0120u | into); // add wI,w9,w10
            };
            const auto append_scalar_address = [&](std::vector<u32> &words,
                                                   std::vector<native_ci::patch> &patches,
                                                   bool direct, bool write, bool address16,
                                                   bool has_base, bool has_index, u32 scale,
                                                   u32 byte_offset_reg = 31,
                                                   u32 access_bytes = 0,
                                                   u32 operand_bytes = 0) {
                const size_t displacement = words.size() * sizeof(u32);
                words.insert(words.end(), {
                    0xd2800009u, 0xf2a00009u, 0xf2c00009u, 0xf2e00009u});
                patches.push_back({.kind = native_ci::patch_kind::constant64,
                                   .offset = displacement,
                                   .parameter_id = P_DISPLACEMENT,
                                   .reg = 9});
                if (has_base) {
                    const size_t at = words.size() * sizeof(u32);
                    words.push_back(0x0b000129u);
                    patches.push_back({.kind = native_ci::patch_kind::a64_rm,
                                       .offset = at, .parameter_id = P_BASE});
                }
                if (has_index) {
                    const size_t at = words.size() * sizeof(u32);
                    words.push_back(0x0b000129u | (scale << 10));
                    patches.push_back({.kind = native_ci::patch_kind::a64_rm,
                                       .offset = at, .parameter_id = P_INDEX});
                }
                if (byte_offset_reg != 31)
                    words.push_back(a64_rr(
                        0x0b000000u, 9, 9, byte_offset_reg));
                if (address16) words.push_back(0x53003d29u); // uxth w9,w9
                else if (segmented && access_bytes && !has_base && !has_index &&
                         byte_offset_reg == 31)
                    words.push_back(0x2a0903e9u); // mov w9,w9
                if (segment_rest) {
                    error = "Multi-part operand without its rest check";
                    return;
                }
                if (segmented && access_bytes)
                    append_segment_check(words, patches, 30, 9, access_bytes, operand_bytes,
                                         SEGMENT_OPERAND, write);
                if (direct && !write) {
                    words.push_back(0x2a0903eau); // mov w10,w9
                } else {
                    const size_t at = words.size() * sizeof(u32);
                    words.push_back(0xf940026au);
                    patches.push_back({.kind = native_ci::patch_kind::a64_uimm12,
                                       .offset = at,
                                       .parameter_id = write ? P_WRITE_WINDOW : P_READ_WINDOW,
                                       .scale_log2 = 3});
                    words.push_back(0x8b29414au); // add x10,x10,w9,uxtw
                }
            };
            const auto append_segment_rest = [&](std::vector<u32> &words) {
                if (!segment_rest) return;
                segment_rest = false;
                segment_checks.push_back({words.size(), SEGMENT_OPERAND});
                segment_words = &words;
                words.push_back(0x3500001eu); // cbnz w30,arm
            };
            constexpr std::array<u32, 3> scalar_load{
                0x3940014bu, 0x7940014bu, 0xb940014bu};
            constexpr std::array<u32, 3> scalar_store{
                0x3900014bu, 0x7900014bu, 0xb900014bu};
            constexpr std::array<u8, 3> scalar_bytes{1, 2, 4};

            const auto append_scalar_parameter = [&](
                    std::vector<u32> &words, std::vector<native_ci::patch> &patches,
                    u32 output, u64 parameter, u32 initial, u32 bits, bool high) {
                const size_t at = words.size() * sizeof(u32);
                if (bits == 32) {
                    words.push_back(a64_rr(0x2a000000u, output, 31, initial));
                    patches.push_back({.kind = native_ci::patch_kind::a64_rm,
                        .offset = at, .parameter_id = parameter,
                        .initial_bits = static_cast<u8>(initial)});
                } else {
                    words.push_back(a64_ubfx_w(
                        output, initial, bits == 8 && high ? 8 : 0, bits));
                    patches.push_back({.kind = native_ci::patch_kind::a64_rn,
                        .offset = at, .parameter_id = parameter,
                        .initial_bits = static_cast<u8>(initial)});
                }
            };
            const auto append_scalar_immediate = [&](
                    std::vector<u32> &words, std::vector<native_ci::patch> &patches,
                    u32 output, u32 bits) {
                const size_t at = words.size() * sizeof(u32);
                words.insert(words.end(), {
                    0xd2800000u | output, 0xf2a00000u | output,
                    0xf2c00000u | output, 0xf2e00000u | output});
                patches.push_back({.kind = native_ci::patch_kind::constant64,
                    .offset = at, .parameter_id = P_IMMEDIATE,
                    .reg = static_cast<u8>(output)});
                if (bits != 32)
                    words.push_back(a64_ubfx_w(output, output, 0, bits));
                else
                    words.push_back(a64_rr(0x2a000000u, output, 31, output));
            };
            const auto append_scalar_result = [&](
                    std::vector<u32> &words, u32 operation, u32 bits) {
                const bool subtract = operation == 3 || operation == 5 || operation == 7;
                if (operation == 2 || operation == 3) {
                    words.push_back(a64_ubfx_x(11, 6, 29, 1)); // incoming CF
                    words.push_back(a64_rr(0x8b000000u, 11, 10, 11));
                    words.push_back(a64_rr(subtract ? 0xcb000000u : 0x8b000000u,
                                           11, 9, 11));
                } else {
                    const u32 base = operation == 0        ? 0x0b000000u
                                   : subtract                         ? 0x4b000000u
                                   : operation == 1                   ? 0x2a000000u
                                   : operation == 4 || operation == 8 ? 0x0a000000u
                                   : 0x4a000000u;
                    words.push_back(a64_rr(base, 11, 9, 10));
                }
                if (bits != 32) words.push_back(a64_ubfx_w(11, 11, 0, bits));
            };
            const auto append_scalar_write = [&](
                    std::vector<u32> &words, std::vector<native_ci::patch> &patches,
                    u32 value, u64 parameter, u32 initial, u32 bits, bool high) {
                const size_t at = words.size() * sizeof(u32);
                words.push_back(bits == 32
                    ? a64_rr(0x2a000000u, initial, 31, value)
                    : (bits == 16    ? 0x33003c00u
                                  : high ? 0x33181c00u : 0x33001c00u) |
                          (value << 5) | initial);
                patches.push_back({.kind = native_ci::patch_kind::a64_rd,
                    .offset = at, .parameter_id = parameter,
                    .initial_bits = static_cast<u8>(initial)});
            };
            const auto append_scalar_destination = [&](
                    std::vector<u32> &words, std::vector<native_ci::patch> &patches,
                    u32 bits, bool high) {
                append_scalar_write(
                    words, patches, 11, P_DESTINATION, 3, bits, high);
            };

            // Group-2 shifts and rotates: counts are captured before the destination, which
            // matters for CL/CH/ECX destinations.
            const auto set_internal_bne = [](std::vector<u32> &words, size_t at,
                                             size_t target) {
                const i64 delta = static_cast<i64>(target) - static_cast<i64>(at);
                assert(delta >= -(i64{1} << 18) && delta < (i64{1} << 18));
                words[at] = 0x54000001u |
                    ((static_cast<u32>(delta) & 0x7ffffu) << 5);
            };
            const auto a64_bfi_x = [](u32 rd, u32 rn, u32 lsb, u32 width) {
                return 0xb3400000u | (((64 - lsb) & 63) << 16) |
                    ((width - 1) << 10) | (rn << 5) | rd;
            };

#include "baseline_stack_templates.inc"
            const auto a64_lsl_w = [](u32 rd, u32 rn, u32 shift) {
                return 0x53000000u | (((32 - shift) & 31) << 16) |
                    ((31 - shift) << 10) | (rn << 5) | rd;
            };
            const auto a64_lsl_x = [](u32 rd, u32 rn, u32 shift) {
                return 0xd3400000u | (((64 - shift) & 63) << 16) |
                    ((63 - shift) << 10) | (rn << 5) | rd;
            };
            const auto a64_lsr_x = [](u32 rd, u32 rn, u32 shift) {
                return 0xd3400000u | (shift << 16) | (63u << 10) |
                    (rn << 5) | rd;
            };
#include "baseline_shift_templates.inc"

#include "baseline_alu_templates.inc"

#include "baseline_memory_move_templates.inc"

#include "baseline_status_templates.inc"

            const auto append_irq_exit = [&](std::vector<u32> &words,
                                             std::vector<native_ci::patch> &patches) {
                append_boundary_cycles(words, patches);
                append_service_call(words, patches);
                const auto at = [&] { return words.size() * sizeof(u32); };
                size_t o = at();
                words.push_back(0xf900027fu); // str xzr,[x19,#nbp]
                patches.push_back({.kind = native_ci::patch_kind::a64_uimm12, .offset = o,
                                   .parameter_id = P_GATE_NBP, .scale_log2 = 3});
                o = at();
                words.push_back(0xf900027fu); // str xzr,[x19,#nbci]
                patches.push_back({.kind = native_ci::patch_kind::a64_uimm12, .offset = o,
                                   .parameter_id = P_GATE_NBCI, .scale_log2 = 3});
                words.push_back(0x52800029u); // mov w9,#1
                o = at();
                words.insert(words.end(), {0xd280000au, 0xf2a0000au, 0xf2c0000au, 0xf2e0000au});
                patches.push_back({.kind = native_ci::patch_kind::constant64, .offset = o,
                                   .parameter_id = P_VIRTUAL_END, .reg = 10});
                words.insert(words.end(), {0x8b0a026au, 0x39000149u});
                o = at();
                words.push_back(0xf9400260u | ret); // ldr xRET,[x19,#forced]
                patches.push_back({.kind = native_ci::patch_kind::a64_uimm12, .offset = o,
                                   .parameter_id = P_FORCED_BOUNDARY, .scale_log2 = 3});
                words.insert(words.end(), {0xd2800017u, 0xd61f0000u | (ret << 5)});
            };
            const auto irq_test = [&](std::vector<u32> &words,
                                      std::vector<native_ci::patch> &patches) {
                size_t o = words.size() * sizeof(u32);
                words.push_back(0x39400269u); // ldrb w9,[x19,#pin_intr]
                patches.push_back({.kind = native_ci::patch_kind::a64_uimm12, .offset = o,
                                   .parameter_id = P_GATE_PIN, .scale_log2 = 0});
                o = words.size() * sizeof(u32);
                words.push_back(0x3940026au); // ldrb w10,[x19,#IF]
                patches.push_back({.kind = native_ci::patch_kind::a64_uimm12, .offset = o,
                                   .parameter_id = P_GATE_IF, .scale_log2 = 0});
                words.push_back(0x6a0a013fu); // tst w9,w10
                const size_t branch = words.size();
                words.push_back(0);
                return branch;
            };
            {
                std::vector<u32> words;
                std::vector<native_ci::patch> patches;
                outlined_code cold;
                auto &exit = cold.words;
                auto &exit_patches = cold.patches;
                size_t o = exit.size() * sizeof(u32);
                exit.insert(exit.end(), {0xd280000au, 0xf2a0000au, 0xf2c0000au, 0xf2e0000au});
                exit_patches.push_back({.kind = native_ci::patch_kind::constant64, .offset = o,
                                        .parameter_id = P_GATE_EIP, .reg = 10});
                exit_patches.push_back({.kind = native_ci::patch_kind::a64_rn,
                                        .offset = exit.size() * sizeof(u32),
                                        .parameter_id = P_EIP_BASE, .initial_bits = 20});
                exit.push_back(0x0b0a0294u); // add w20,wBase,w10
                exit.push_back(0x2a1403eau); // mov w10,w20
                o = exit.size() * sizeof(u32);
                exit.push_back(0xb900026au); // str w10,[x19,#eip]
                exit_patches.push_back({.kind = native_ci::patch_kind::a64_uimm12, .offset = o,
                                        .parameter_id = P_GATE_EIP_SLOT, .scale_log2 = 2});
                append_charge(exit, exit_patches, P_GATE_CYCLES, true);
                append_irq_exit(exit, exit_patches);
                const size_t branch = irq_test(words, patches);
                words[branch] = 0x54000001u; // b.ne
                cold.enter(branch, 0);
                const size_t tail = words.size();
                words.push_back(0xd61f0000u | (ret << 5));
                patches.push_back({.kind = native_ci::patch_kind::terminal,
                                   .offset = tail * sizeof(u32), .reg = ret});
                if (!define_outlined(shadow_gate, words, patches, no_recovery, cold)) return;
            }
            for (u32 large = 0; large < 2; ++large)
            for (u32 synchronous = 0; synchronous < 2; ++synchronous) {
                std::vector<u32> words;
                std::vector<native_ci::patch> patches;
                outlined_code cold;
                const size_t eip = cold.words.size() * sizeof(u32);
                cold.words.push_back(0xb9000274u); // str w20,[x19,#eip]
                cold.patches.push_back({.kind = native_ci::patch_kind::a64_uimm12,
                                        .offset = eip, .parameter_id = P_EIP,
                                        .scale_log2 = 2});
                append_irq_exit(cold.words, cold.patches);
                const size_t bytes = words.size() * sizeof(u32);
                words.push_back(0x11000294u); // add w20,w20,#bytes
                patches.push_back({.kind = native_ci::patch_kind::a64_uimm12, .offset = bytes,
                                   .parameter_id = P_BLOCK_BYTES});
                append_charge(words, patches, P_MODELED_SUM, large);
                const size_t branch = irq_test(words, patches);
                words[branch] = 0x54000001u; // b.ne
                cold.enter(branch, 0);
                append_dispatch(words, patches, synchronous);
                if (!define_outlined((synchronous ? suffix_gate_exit : suffix_gate)[large],
                                     words, patches, no_recovery, cold)) return;
            }
            const auto append_sync_test = [&](std::vector<u32> &words,
                                              std::vector<native_ci::patch> &patches) {
                const auto byte = [&](u32 word, u64 parameter) {
                    const size_t at = words.size() * sizeof(u32);
                    words.push_back(word);
                    patches.push_back({.kind = native_ci::patch_kind::a64_uimm12, .offset = at,
                                       .parameter_id = parameter, .scale_log2 = 0});
                };
                byte(0x39400269u, P_F_TF); // ldrb w9,[x19,#TF]
                for (const u64 parameter : {P_INHIBIT, P_HALTED, P_RF_PENDING}) {
                    byte(0x3940026au, parameter); // ldrb w10,[x19,#byte]
                    words.push_back(0x2a0a0129u); // orr w9,w9,w10
                }
                const size_t vbe = words.size() * sizeof(u32);
                words.insert(words.end(), {0xd280000au, 0xf2a0000au, 0xf2c0000au, 0xf2e0000au});
                patches.push_back({.kind = native_ci::patch_kind::constant64, .offset = vbe,
                                   .parameter_id = P_VIRTUAL_END, .reg = 10});
                words.insert(words.end(), {0x8b0a026au, 0x3940014au, // add x10,x19,x10; ldrb w10,[x10]
                                           0x2a0a0129u}); // orr w9,w9,w10
                const size_t branch = words.size();
                words.push_back(0x35000009u); // cbnz w9
                return branch;
            };
            for (u32 large = 0; large < 3; ++large) {
                const bool region = large == 2;
                for (u32 dynamic = 0; dynamic < 2; ++dynamic) {
                    std::vector<u32> words;
                    std::vector<native_ci::patch> patches;
                    if (!region) {
                        const size_t bytes = words.size() * sizeof(u32);
                        words.push_back(0x11000294u); // add w20,w20,#bytes
                        patches.push_back({.kind = native_ci::patch_kind::a64_uimm12,
                                           .offset = bytes, .parameter_id = P_BLOCK_BYTES});
                        append_charge(words, patches, P_MODELED_SUM, large);
                    }
                    const size_t branch = append_sync_test(words, patches);
                    auto &target = region ? (dynamic ? region_suffix_sync_dynamic : region_suffix_sync)
                                          : (dynamic ? suffix_sync_dynamic : suffix_sync)[large];
                    if (!dynamic) {
                        const size_t dispatch = words.size();
                        append_dispatch(words, patches, false);
                        words[branch] |= static_cast<u32>(dispatch + 4 - branch) << 5;
                        if (!target.define_aarch64(words, patches, no_recovery, error)) return;
                        continue;
                    }
                    outlined_code cold;
                    cold.enter(branch, 0);
                    append_dynamic_dispatch(words, patches);
                    append_forced_exit(cold.words, cold.patches);
                    cold.patches.pop_back();
                    if (!define_outlined(target, words, patches, no_recovery, cold)) return;
                }
            }

            for (u32 cs32 = 0; cs32 < 2; ++cs32) {
                std::vector<u32> words;
                std::vector<native_ci::patch> patches;
                outlined_code cold;
                patches.push_back({.kind = native_ci::patch_kind::a64_rn, .offset = 0,
                                   .parameter_id = P_EIP_BASE, .initial_bits = 20});
                patches.push_back({.kind = native_ci::patch_kind::a64_uimm12, .offset = 0,
                                   .parameter_id = P_FETCH_NEXT});
                words.push_back(0x91000289u); // add x9,xBase,#next
                patches.push_back({.kind = native_ci::patch_kind::a64_uimm12, .offset = 4,
                                   .parameter_id = P_CS_LIMIT, .scale_log2 = 2});
                words.push_back(0xb940026au); // ldr w10,[x19,#cs_limit]
                words.push_back(0xeb0a013fu); // cmp x9,x10
                cold.enter(words.size(), 0);
                words.push_back(0x54000008u); // b.hi
                const size_t tail = words.size();
                words.push_back(0xd61f0000u | (ret << 5));
                patches.push_back({.kind = native_ci::patch_kind::terminal,
                                   .offset = tail * sizeof(u32), .reg = ret});
                if (cs32) {
                    cold.words.push_back(0xf140413fu); // cmp x9,#0x10000
                    cold.links.push_back({cold.words.size(), true, tail, false});
                    cold.words.push_back(0x54000002u); // b.hs
                }
                append_post_fetch_fault(cold.words, cold.patches);
                if (!define_outlined(fetch_check[cs32], words, patches, no_recovery, cold))
                    return;
            }

#include "baseline_flags_image_templates.inc"

#include "baseline_bound_enter_templates.inc"

            {
#include "baseline_x87_fragments.inc"
#include "baseline_x87_templates.inc"
            }

            // The source selector, and an LxS offset, is read first.
            // Only then do ESP or the pointer's GPR change.
            {
#include "baseline_segment_fragments.inc"
#include "baseline_segment_templates.inc"
            }

#include "baseline_string_templates.inc"

#include "baseline_port_templates.inc"

#include "baseline_system_templates.inc"

            if (!segment_checks.empty() || segment_rest || segment_rep)
                error = "Segment check left without its arm";
            if (!error.empty()) return;
            valid = true;
#else
            error = "Hand-written baseline templates require AArch64";
#endif
        }
    };

    static bool report_baseline_library(const baseline_template_library &library,
                                        const char *name) {
        if (!library.valid)
            fprintf(stderr, "[x86-baseline] %s template library is invalid: %s\n", name,
                    library.error.c_str());
        return library.valid;
    }

    // A function-local static of a class template is a weak definition, which Mach-O cannot
    // zero-fill.
    static const baseline_template_library &baseline_templates(
            u8 segmentation = baseline_template_library::FLAT_LIBRARY) {
        using L = baseline_template_library;
        if (segmentation == L::GENERAL_LIBRARY) {
            static const L &library = *new L(L::GENERAL_LIBRARY);
            [[maybe_unused]] static const bool reported = report_baseline_library(library, "general");
            return library;
        }
        if (segmentation == L::SEGMENTED_LIBRARY) {
            static const L &library = *new L(L::SEGMENTED_LIBRARY);
            [[maybe_unused]] static const bool reported =
                report_baseline_library(library, "segmented");
            return library;
        }
        static const L &library = *new L();
        [[maybe_unused]] static const bool reported = report_baseline_library(library, "flat");
        return library;
    }

#include "baseline_checked.inc"

#include "baseline_x87_simd_forms.inc"

    struct baseline_region_edge {
        size_t node, edge;
        u32 block;
    };

    static bool append_baseline_region_control(
        native_block &artifact, u32 block_index, native_ci::sequence &image,
        std::vector<std::pair<size_t, size_t>> &suffix_edges,
        std::vector<baseline_region_edge> &graph_edges, bool &falls_through,
        const x86_mir_layout &layout, bool publish_exit_eip, bool dynamic, bool wait_idles, std::string &error,
        u64 *host_conditions = nullptr) {
#if defined(__aarch64__) && X86_JIT_FLAG_NZCV
        if (!artifact.region || block_index >= artifact.region->blocks.size()) {
            error = "Invalid copied CFG control block";
            return false;
        }
        const auto &block = artifact.region->blocks[block_index];
        if (!block.count || block.first + block.count > artifact.icount ||
            block.successors.size() > 2 ||
            (block.terminal == region::flow::conditional && block.successors.size() != 2)) {
            error = "Copied CFG control shape disagrees with its region";
            return false;
        }
        std::vector<u32> words;
        std::vector<native_ci::patch> patches;
        struct pending_edge { size_t offset; u32 block; bool suffix; };
        std::vector<pending_edge> outgoing;
        const auto word = [&](u32 value) {
            const size_t offset = words.size() * sizeof(u32);
            words.push_back(value);
            return offset;
        };
        const auto mov_w10 = [&](u32 value) {
            word(0x5280000au | ((value & 0xffffu) << 5));
            word(0x72a0000au | (((value >> 16) & 0xffffu) << 5));
        };
        const auto exit = [&](u32 target, bool suffix) {
            const size_t offset = word(0x14000000u);
            outgoing.push_back({offset, target, suffix});
        };

        const u32 budget = baseline_host_register(X86_JIT_HR_BUDGET);
        if (block.raw_cycles < 4096) {
            word(0x91000000u | (block.raw_cycles << 10) | (budget << 5) | budget);
        } else {
            mov_w10(block.raw_cycles);
            word(0x8b0a0000u | (budget << 5) | budget); // add R,R,x10
        }
#if defined(PC_CI_RUNTIME_PROFILES) || (defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG)
        if (block.count >= 4096) {
            error = "Copied CFG retirement increment is out of range";
            return false;
        }
        word(0x910001ceu | (block.count << 10)); // add x14,x14,#count
#endif

        const auto emit_path = [&](const native_region_layout::edge *edge) {
            const bool external = !edge || edge->block == region::no_index;
            const bool checkpoint = external || edge->checkpoint;
            if (checkpoint) {
                if (edge) {
                    mov_w10(edge->guest_offset);
                    word(0x0b0a0114u); // add w20,w8,w10
                }
            }
            const region::wait_costs &wait_costs = edge ? edge->wait_cost : block.wait_cost;
            const u32 wait_cost = wait_costs[0];
            const bool several = wait_costs[1] != 0; // the lap measured is one of them: x9 holds the one it is
            const u32 wait_mark = edge ? edge->wait_mark : block.wait_mark;
            if (wait_cost && wait_idles) {
                // As emit_wait_call_edge; the host's flags may be the guest's and stay. EIP is in w20.
                const auto constant = [&](u32 reg, u32 value) {
                    word(0x52800000u | ((value & 0xffffu) << 5) | reg);
                    word(0x72a00000u | (((value >> 16) & 0xffffu) << 5) | reg);
                };
                const auto field = [&](u32 base, i64 offset, u32 scale, u32 reg) {
                    word(base | (static_cast<u32>(offset >> scale) << 10) | (19u << 5) | reg);
                };
                const auto branch = [&](u32 base) { return word(base) / sizeof(u32); };
                const auto land = [&](size_t at) {
                    words[at] |= static_cast<u32>(words.size() - at) << 5;
                };
                field(0xf9400000u, layout.wait_cycle_budget, 3, 10); // ldr x10,[budget]
                field(0xf9000000u, layout.wait_cycle_budget, 3, budget); // str R,[budget]
                field(0xb9400000u, layout.wait_cycle_from, 2, 11); // ldr w11,[from]
                size_t lap = SIZE_MAX;
                if (several) {
                    word(0xcb0a000au | (budget << 5)); // sub x10,R,x10
                    std::vector<size_t> matched;
                    for (size_t n = 0; n < wait_costs.size() && wait_costs[n]; ++n) {
                        constant(9, wait_costs[n]);
                        word(0xeb09015fu); // cmp x10,x9
                        matched.push_back(branch(0x54000000u)); // b.eq matched
                    }
                    lap = branch(0x14000000u); // b first
                    for (const size_t at : matched) land(at);
                } else {
                    constant(9, wait_cost);
                    word(0xcb0a000au | (budget << 5)); // sub x10,R,x10
                    word(0xcb09014au); // sub x10,x10,x9
                    lap = branch(0xb500000au); // cbnz x10,first
                }
                constant(10, wait_mark);
                word(0x4a0a016bu); // eor w11,w11,w10
                const size_t again = branch(0x3400000bu); // cbz w11,second
                word(0x5280000au | (0x8000u << 5) | 0x00200000u); // movz w10,#0x8000,lsl #16
                word(0x4a0a016bu); // eor w11,w11,w10
                const size_t other = branch(0x3500000bu); // cbnz w11,first
                field(0xb9000000u, layout.wait_cycle_from, 2, 31); // str wzr,[from]
                size_t due = SIZE_MAX, passed = SIZE_MAX;
                if (!dynamic) {
                    due = branch(0xb6f80000u | budget); // tbz R,#63,done
                    word(0xcb0003eau | (budget << 16)); // neg x10,R
                    word(0xd100054au); // sub x10,x10,#1
                    word(0x9ac9094bu); // udiv x11,x10,x9
                    word(0x9b097d6au); // mul x10,x11,x9
                    word(0x8b0a0000u | (budget << 5) | budget); // add R,R,x10
                    field(0xf9400000u, layout.wait_idle_ticks, 3, 11);
                    word(0x8b0a016bu); // add x11,x11,x10
                    field(0xf9000000u, layout.wait_idle_ticks, 3, 11);
                    field(0xf9400000u, layout.wait_idles, 3, 11);
                    word(0x9100056bu); // add x11,x11,#1
                    field(0xf9000000u, layout.wait_idles, 3, 11);
                    passed = branch(0x14000000u); // b done
                } else {
                    // Dynamic timing: out at the head (w20) with the board told to park, as the forced exit leaves.
                    const u32 ret = baseline_host_register(X86_JIT_HR_RET);
                    word(0x52800029u); // mov w9,#1
                    field(0x39000000u, layout.wait_parked, 0, 9); // strb w9,[wait_parked]
                    field(0xf9400000u, layout.ccdl, 3, 10); // ldr x10,[deadline]
                    word(0x8b00014au | (budget << 16)); // add x10,x10,R
                    field(0xf9400000u, layout.clock_bias, 3, 11); // ldr x11,[bias]
                    word(0x8b0b014au); // add x10,x10,x11
                    field(0xf9000000u, layout.cycles, 3, 10); // str x10,[cycles]
                    const u64 vbe = static_cast<u64>(layout.vbe);
                    word(0xd280000au | static_cast<u32>(vbe & 0xffffu) << 5);
                    word(0xf2a0000au | static_cast<u32>((vbe >> 16) & 0xffffu) << 5);
                    word(0xf2c0000au | static_cast<u32>((vbe >> 32) & 0xffffu) << 5);
                    word(0xf2e0000au | static_cast<u32>((vbe >> 48) & 0xffffu) << 5);
                    word(0x8b0a026au); // add x10,x19,x10
                    word(0x39000149u); // strb w9,[x10]
                    field(0xf9400000u, layout.host_dispatch_forced_boundary, 3, ret); // ldr ret,[forced]
                    word(0xd2800017u); // mov x23,#0
                    word(0xd61f0000u | (ret << 5)); // br ret
                }
                land(again);
                constant(10, wait_call_second_mark(wait_mark));
                field(0xb9000000u, layout.wait_cycle_from, 2, 10);
                const size_t marked = branch(0x14000000u); // b done
                if (several) words[lap] |= static_cast<u32>(words.size() - lap); // b
                else land(lap);
                land(other);
                constant(10, wait_mark);
                field(0xb9000000u, layout.wait_cycle_from, 2, 10);
                if (due != SIZE_MAX) {
                    words[due] |= (static_cast<u32>(words.size() - due) & 0x3fffu) << 5;
                    words[passed] |= static_cast<u32>(words.size() - passed);
                }
                words[marked] |= static_cast<u32>(words.size() - marked);
            }
            if (external) {
                exit(region::no_index, true);
            } else if (checkpoint) {
                if (dynamic) word(0xf81f827fu); // stur xzr,[x19,#-8]
                word(0xb7f80040u | budget); // tbnz R,#63,+8
                exit(region::no_index, true);
                exit(edge->block, false);
            } else {
                exit(edge->block, false);
            }
        };

        const u32 next = block_index + 1 < artifact.region->blocks.size()
            ? block_index + 1 : region::no_index;
        const auto ends_next = [&](const native_region_layout::edge *edge) {
            return edge && edge->block != region::no_index ? edge->block == next
                                                           : next == region::no_index;
        };
        const native_region_layout::edge *last = nullptr;
        if (block.successors.size() == 2) {
            const auto &terminal = artifact.cells[block.first + block.count - 1];
            const bool loop = terminal.opcode >= 0xe0 && terminal.opcode <= 0xe3;
            if (!loop) {
                const bool short_form = terminal.opcode != 0x0f;
                const u8 cc = (short_form ? terminal.opcode : terminal.opcode2) & 15;
                const i32 host = baseline_host_condition(cc, image.host_nzcv());
                if (host >= 0) {
                    word(0x1a9f07ebu | (static_cast<u32>(host ^ 1) << 12)); // cset w11,host
                    artifact.landing_checks[block.first + block.count - 1] |=
                        baseline_template_library::LANDS_HOST_NZCV;
                    if (host_conditions) ++*host_conditions;
                } else {
                    auto condition = baseline_condition_words(cc);
                    words.insert(words.end(), condition.begin(), condition.end());
                }
            }
            const bool taken_last = !ends_next(&block.successors[0]) ||
                                    ends_next(&block.successors[1]);
            const size_t branch = words.size();
            words.push_back(0);
            emit_path(&block.successors[taken_last ? 0 : 1]);
            const size_t second = words.size();
            const size_t distance = second - branch;
            if (distance >= (size_t{1} << 18)) {
                error = "Copied CFG condition weave is out of range";
                return false;
            }
            words[branch] = (taken_last ? 0x3500000bu : 0x3400000bu) |
                            (static_cast<u32>(distance) << 5);
            last = &block.successors[taken_last ? 1 : 0];
            emit_path(last);
        } else if (!block.successors.empty()) {
            last = &block.successors[0];
            emit_path(last);
        } else {
            if (publish_exit_eip) {
                const u32 last = block.first + block.count - 1;
                mov_w10(artifact.region->sites[last].next_offset);
                word(0x0b0a0114u); // add w20,w8,w10
            }
            emit_path(nullptr);
        }
        if (outgoing.empty() || outgoing.back().offset + sizeof(u32) != words.size() * sizeof(u32)) {
            error = "Copied CFG control fragment has no terminal edge";
            return false;
        }
        const u8 ret = baseline_host_register(X86_JIT_HR_RET);
        for (size_t n = 0; n + 1 < outgoing.size(); ++n)
            patches.push_back({.kind = native_ci::patch_kind::edge,
                               .offset = outgoing[n].offset});
        words.back() = 0xd61f0000u | (ret << 5);
        patches.push_back({.kind = native_ci::patch_kind::terminal,
                           .offset = outgoing.back().offset, .reg = ret});
        native_ci::instruction_template control;
        const std::array<native_ci::recovery_site, 0> no_recovery{};
        if (!control.define_aarch64(words, patches, no_recovery, error)) return false;
        std::vector<native_ci::parameter> bindings;
        const size_t node = image.bodies().size();
        image.fall_through_next();
        if (!image.append_control(control, bindings, error)) return false;
        for (size_t n = 0; n < outgoing.size(); ++n) {
            const size_t edge = n + 1 == outgoing.size() ? 0 : n + 1;
            if (outgoing[n].suffix) suffix_edges.push_back({node, edge});
            else if (outgoing[n].block >= artifact.region->blocks.size()) {
                error = "Copied CFG control names an invalid block";
                return false;
            } else graph_edges.push_back({node, edge, outgoing[n].block});
        }
        falls_through = ends_next(last);
        return true;
#else
        error = "Copied CFG controls require the AArch64 NZCV ABI";
        return false;
#endif
    }

#include "baseline_hypercall_plan.inc"

    // A write of CR0, CR4 or MXCSR: MOV CR, CLTS, LMSW, RSM, FXRSTOR, LDMXCSR.
    static u8 baseline_sse_spoils(const cell_t &cell) {
        using L = baseline_template_library;
        constexpr u8 every = L::SIMD_PROVES_GUARD | L::SIMD_PROVES_ROUNDING | L::X87_PROVES_GUARD;
        if ((cell.opcode >= 0xd8 && cell.opcode <= 0xdf) || cell.opcode == 0x9b)
            return L::SIMD_PROVES_ROUNDING;
        if (cell.opcode == 0x0f) {
            switch (cell.opcode2) {
                case 0x00: case 0x01: case 0x05: case 0x06: case 0x07: case 0x20: case 0x21:
                case 0x22: case 0x23: case 0x30: case 0x34: case 0x35: case 0xaa: case 0xae:
                case 0xff:
                    return every;
                default:
                    return 0;
            }
        }
        switch (cell.opcode) {
            case 0x9a: case 0xca: case 0xcb: case 0xcc: case 0xcd: case 0xce: case 0xcf:
            case 0xea: case 0xf1: case 0xf4:
                return every;
            case 0xff: {
                const u32 reg = (cell.modrm >> 3) & 7u;
                return cell.has_modrm && (reg == 3 || reg == 5) ? every : 0;
            }
            default:
                return 0;
        }
    }

    static bool baseline_uses_stack(const cell_t &cell) {
        const u8 op = cell.opcode;
        const u8 sub = static_cast<u8>((cell.modrm >> 3) & 7);
        switch (op) {
            case 0x06: case 0x07: case 0x0e: case 0x16: case 0x17: case 0x1e: case 0x1f:
            case 0x60: case 0x61: case 0x68: case 0x6a: case 0x8f: case 0x9c: case 0x9d:
            case 0xc2: case 0xc3: case 0xc8: case 0xc9: case 0xe8:
                return true;
            case 0xff:
                return cell.has_modrm && (sub == 2 || sub == 6);
            case 0x0f:
                return cell.opcode2 == 0xa0 || cell.opcode2 == 0xa1 ||
                       cell.opcode2 == 0xa8 || cell.opcode2 == 0xa9;
            default:
                return op >= 0x50 && op <= 0x5f;
        }
    }

    static void append_sync_bindings(std::vector<native_ci::parameter> &bindings,
                                     const x86_mir_layout &layout) {
        bindings.insert(bindings.end(), {
            {baseline_template_library::P_F_TF, static_cast<u64>(layout.f_tf)},
            {baseline_template_library::P_INHIBIT, static_cast<u64>(layout.interrupt_inhibit)},
            {baseline_template_library::P_HALTED, static_cast<u64>(layout.halted)},
            {baseline_template_library::P_RF_PENDING, static_cast<u64>(layout.rf_pending)}});
    }

    // A near transfer whose target is known only when it runs: RET, JMP/CALL r/m.
    static bool baseline_cs_pin_indirect(const cell_t &cell) {
        return cell.opcode == 0xc2 || cell.opcode == 0xc3 ||
               (cell.opcode == 0xff && cell.has_modrm &&
                (((cell.modrm >> 3) & 7) == 2 || ((cell.modrm >> 3) & 7) == 4));
    }

    // A 16-bit transfer wraps IP.
    static bool baseline_within_cs_pin(const native_block &artifact) {
        const u64 start = artifact.dbg_eip, pin = artifact.cs_pin_limit;
        u64 extent = artifact.key.byte_span;
        if (artifact.region)
            for (const auto &site : artifact.region->sites)
                extent = std::max<u64>(extent, site.next_offset);
        if (start + extent + 15 > pin) return false;
        for (u32 n = 0; n < artifact.icount; ++n) {
            const cell_t &cell = artifact.cells[n];
            const bool jcc_short = cell.opcode >= 0x70 && cell.opcode <= 0x7f;
            const bool jcc_near = cell.opcode == 0x0f && cell.opcode2 >= 0x80 &&
                                  cell.opcode2 <= 0x8f;
            const bool loop = cell.opcode >= 0xe0 && cell.opcode <= 0xe3;
            const bool jmp_short = cell.opcode == 0xeb;
            const bool rel_full = cell.opcode == 0xe8 || cell.opcode == 0xe9;
            if (!jcc_short && !jcc_near && !loop && !jmp_short && !rel_full) continue;
            if (cell.has_modrm || cell.immediate_count != 1) return false;
            if (!cell.osize32) return false;
            const i64 displacement = (jcc_short || loop || jmp_short)
                ? static_cast<i8>(cell.immediate0) : static_cast<i32>(cell.immediate0);
            const u64 next = artifact.region ? artifact.region->sites[n].next_offset
                                             : u64{cell.pc_offset} + cell.length;
            const i64 target = static_cast<i64>(start + next) + displacement;
            if (target < 0 || static_cast<u64>(target) > pin) return false;
        }
        return true;
    }

    static bool build_baseline_register_image_once(
        native_block &artifact, native_ci::sequence &image, std::string &error,
        state *build_state, const std::vector<bool> &general_cells, u32 &general_retry) {
        const auto &flat_library = baseline_templates();
        const auto &library = flat_library;
        const x86_mir_layout *layout = build_state ? &build_state->layout : nullptr;
        if (!library.valid ||
            artifact.cells.size() != static_cast<size_t>(artifact.icount) + 1) {
            error = library.valid ? "Invalid baseline register owner" : library.error;
            return false;
        }
        native_ci::sequence &result = image;
        result.reset();
        const u64 cs_pin_bit = artifact.snap_mask & C::NSM_CS_PIN_MASK;
        const bool cs_pinned = layout && cs_pin_bit && artifact.cs_pin_limit &&
                               (artifact.key.mode & 1) && baseline_within_cs_pin(artifact);
        if (cs_pinned) build_state->baseline_cs_pinned++;
        const bool cs_segmented = !cs_pinned &&
                                  (!(artifact.snap_mask & (C::NSM_FLAT0 << SEG_CS)) ||
                                   !(artifact.key.mode & 1));
        const bool cs_limited = !cs_pinned && (artifact.key.mode & 0x80u) != 0;
        const bool cs32 = (artifact.key.mode & 1) != 0;
        if (layout) {
            artifact.required_mask = cs_pinned ? cs_pin_bit
                : cs_segmented                 ? 0 : C::NSM_CS4G | (C::NSM_FLAT0 << SEG_CS);
            std::vector<native_ci::parameter> bindings;
            const bool counted = artifact.upgrade_trigger && build_state->upgrade_ring;
            const auto &prefix = artifact.region
                ? (counted ? library.counted_region_prefix : library.region_prefix)
                : (counted ? library.counted_prefix : library.prefix);
            if (!prefix.ready()) {
                error = "Copied baseline prefix is unavailable";
                return false;
            }
            if (counted)
                bindings.insert(bindings.end(), {
                    {baseline_template_library::P_UPGRADE_COUNTER,
                     reinterpret_cast<u64>(&artifact.hotness)},
                    {baseline_template_library::P_UPGRADE_RING,
                     reinterpret_cast<u64>(build_state->upgrade_ring.get())}});
            if (!result.set_prefix(prefix, bindings, error)) return false;
        }
        bool terminal_eip_written = false;
        std::vector<std::pair<size_t, size_t>> suffix_edges;
        std::vector<baseline_region_edge> graph_edges;
        bool control_falls_through = false;
        bool x87_run_live = false;
        u8 sse_ready = 0;
        artifact.landing_checks.assign(artifact.icount, 0);
        std::vector<u32> nzcv_from(artifact.icount, 0);
        u64 nzcv_writes = result.host_nzcv_writes();
        u32 nzcv_since = 0;
        for (u32 n = 0; n < artifact.icount; ++n) {
            const cell_t &cell = artifact.cells[n];
            if (n) sse_ready &= ~baseline_sse_spoils(artifact.cells[n - 1]);
            const bool memory_operand = (cell.has_modrm && !cell.ea.is_reg) ||
                (!cell.has_modrm && ((cell.opcode >= 0xa0 && cell.opcode <= 0xa3) ||
                                     cell.opcode == 0xd7));
            const u32 operand_segment = cell.seg_override >= 0
                ? static_cast<u32>(cell.seg_override)
                : cell.has_modrm ? static_cast<u32>(cell.ea.default_seg)
                                 : static_cast<u32>(SEG_DS);
            const bool segmented_stack = !(artifact.snap_mask & (C::NSM_FLAT0 << SEG_SS)) ||
                !(artifact.snap_mask & C::NSM_SS32);
            const bool string_cell = !cell.has_modrm &&
                ((cell.opcode >= 0xa4 && cell.opcode <= 0xa7) ||
                 (cell.opcode >= 0xaa && cell.opcode <= 0xaf) ||
                 (cell.opcode >= 0x6c && cell.opcode <= 0x6f));
            const bool segmented_cell = layout && (cs_segmented ||
                (cs_pinned && baseline_cs_pin_indirect(cell)) ||
                ((memory_operand || string_cell) && operand_segment < 6 &&
                 !(artifact.snap_mask & (C::NSM_FLAT0 << operand_segment))) ||
                (string_cell && !(artifact.snap_mask & (C::NSM_FLAT0 << SEG_ES))) ||
                (segmented_stack && baseline_uses_stack(cell)));
            const auto shaped = [&](u32 segment) {
                return (artifact.snap_mask & ((C::NSM_SEG0 | C::NSM_ED0) << segment)) != 0;
            };
            const bool general_cell = segmented_cell &&
                ((n < general_cells.size() && general_cells[n]) ||
                 ((memory_operand || string_cell) && operand_segment < 6 &&
                  !shaped(operand_segment)) ||
                 (string_cell && !shaped(SEG_ES)) ||
                 (segmented_stack && baseline_uses_stack(cell) && !shaped(SEG_SS)));
            const u8 segmentation = general_cell
                ? baseline_template_library::GENERAL_LIBRARY
                : baseline_template_library::SEGMENTED_LIBRARY;
            if (segmented_cell && !baseline_templates(segmentation).valid) {
                error = baseline_templates(segmentation).error;
                return false;
            }
            const auto &library = segmented_cell ? baseline_templates(segmentation)
                                                 : flat_library;
            bool operand_bound = false, destination_bound = false, stack_bound = false;
            bool checked_bound = false;
            terminal_eip_written = false;
            bool appended = false;
            const bool block_start = artifact.region && !artifact.region->sites[n].local_retired;
            if (n ? !block_start || control_falls_through : layout != nullptr)
                result.fall_through_next();
            if (block_start) {
                x87_run_live = false;
                sse_ready = 0;
                result.forget_host_nzcv();
            }
            artifact.landing_checks[n] = sse_ready;
            if (result.host_nzcv_writes() != nzcv_writes) {
                nzcv_writes = result.host_nzcv_writes();
                nzcv_since = n;
            }
            nzcv_from[n] = nzcv_since;
            control_falls_through = false;
            const bool region_terminal = artifact.region &&
                n + 1 == artifact.region->blocks[artifact.region->sites[n].block].first +
                         artifact.region->blocks[artifact.region->sites[n].block].count;
            const bool region_direct_edge = region_terminal &&
                !artifact.region->blocks[artifact.region->sites[n].block]
                     .successors.empty() &&
                (((cell.opcode >= 0x70 && cell.opcode <= 0x7f) ||
                  (cell.opcode == 0x0f && cell.opcode2 >= 0x80 && cell.opcode2 <= 0x8f)) ||
                 cell.opcode == 0xe9 || cell.opcode == 0xeb);
            const auto bind_clock = [&](std::vector<native_ci::parameter> &bindings,
                                        bool cycles) {
                const auto put = [&](u64 id, u64 value) {
                    if (std::none_of(bindings.begin(), bindings.end(),
                                     [&](const native_ci::parameter &bound) {
                                         return bound.id == id;
                                     }))
                        bindings.push_back({id, value});
                };
                put(baseline_template_library::P_DEADLINE, static_cast<u64>(layout->ccdl));
                put(baseline_template_library::P_MASTER, static_cast<u64>(layout->ccmc));
                if (!cycles) return;
                put(baseline_template_library::P_CLOCK_BIAS,
                    static_cast<u64>(layout->clock_bias));
                put(baseline_template_library::P_CYCLES, static_cast<u64>(layout->cycles));
            };
            const auto bind_exception_arm = [&](std::vector<native_ci::parameter> &bindings,
                                                u64 helper,
                                                u64 helper_parameter =
                                                    baseline_template_library::P_EXC_HELPER) {
                const bool region = artifact.region != nullptr;
                const u32 guest_offset = region
                    ? artifact.region->sites[n].guest_offset : cell.pc_offset;
                u32 local_prefix{};
                if (region) local_prefix = artifact.region->sites[n].local_cycles;
                else for (u32 i = 0; i < n; ++i)
                    local_prefix += artifact.cells[i].modeled_cycles;
                bindings.insert(bindings.end(), {
                    {baseline_template_library::P_EXC_NZCV,
                     static_cast<u64>(layout->f_nzcv)},
                    {baseline_template_library::P_EXC_PA,
                     static_cast<u64>(layout->f_pa)},
                    {baseline_template_library::P_EXC_PINS_LIVE,
                     static_cast<u64>(layout->gpr_pins_live)},
                    {baseline_template_library::P_EXC_CELL,
                     reinterpret_cast<u64>(&artifact.cells[n])},
                    {baseline_template_library::P_EXC_GUEST_EIP, guest_offset},
                    {baseline_template_library::P_EXC_PREFIX, local_prefix},
                    {helper_parameter, helper}});
                if (std::none_of(bindings.begin(), bindings.end(),
                                 [](const native_ci::parameter &bound) {
                                     return bound.id == baseline_template_library::P_EIP_BASE;
                                 }))
                    bindings.push_back({baseline_template_library::P_EIP_BASE,
                        artifact.region ? 8u : baseline_host_register(X86_JIT_HR_PC)});
                for (u32 i = 0; i < 8; ++i) {
                    bindings.push_back({baseline_template_library::P_EXC_GPR_OFFSET + i,
                                        C::native_gpr_pin_hreg[i]});
                    bindings.push_back({baseline_template_library::P_EXC_GPR_OFFSET + 16 + i,
                                        static_cast<u64>(layout->reg[i])});
                }
                bind_clock(bindings, true);
            };
            const auto bind_branch = [&](std::vector<native_ci::parameter> &bindings, u64 id,
                                         u64 offset, bool target, bool osize32) {
                const auto put = [&](u64 put_id, u64 value) {
                    if (std::none_of(bindings.begin(), bindings.end(),
                                     [&](const native_ci::parameter &bound) {
                                         return bound.id == put_id;
                                     }))
                        bindings.push_back({put_id, value});
                };
                if (!segmented_cell) {
                    u32 eip = static_cast<u32>(artifact.dbg_eip + offset);
                    if (target && !osize32) eip &= 0xffffu;
                    bindings.push_back({id, eip});
                    return;
                }
                bindings.push_back({id, static_cast<u32>(offset)});
                put(baseline_template_library::P_EIP_BASE,
                    artifact.region ? 8u : baseline_host_register(X86_JIT_HR_PC));
                if (target) put(baseline_template_library::P_BRANCH_WIDTH, osize32 ? 31u : 15u);
            };
            const u8 key_mode = static_cast<u8>(artifact.key.mode);
            const bool key_pm = (key_mode & 2) != 0;
            const u8 key_cpl = key_pm ? static_cast<u8>((key_mode >> 3) & 3) : 0;
            const u8 key_iopl = static_cast<u8>((key_mode >> 5) & 3);
            const bool plain = !cell.has_modrm && !cell.immediate_count && !cell.rep &&
                               !cell.has_lock;
            const auto append_exception = [&](u64 helper) {
                std::vector<native_ci::parameter> bindings;
                bind_exception_arm(bindings, helper);
                return result.append(library.exception_only[artifact.region != nullptr],
                                     bindings, error);
            };
            const u64 cell_offset = artifact.region ? artifact.region->sites[n].guest_offset
                                                    : cell.pc_offset;
            const u64 next_offset = artifact.region ? artifact.region->sites[n].next_offset
                                                    : u64{cell.pc_offset} + cell.length;
            const u64 eip_base = artifact.region ? 8 : baseline_host_register(X86_JIT_HR_PC);
            const u64 local_prefix = [&] {
                if (artifact.region) return u64{artifact.region->sites[n].local_cycles};
                u64 sum{};
                for (u32 i = 0; i < n; ++i) sum += artifact.cells[i].modeled_cycles;
                return sum;
            }();
            const auto bind_service = [&](std::vector<native_ci::parameter> &bindings,
                                          u64 helper) {
                bindings.insert(bindings.end(), {
                    {baseline_template_library::P_EXC_NZCV,
                     static_cast<u64>(layout->f_nzcv)},
                    {baseline_template_library::P_EXC_PA, static_cast<u64>(layout->f_pa)},
                    {baseline_template_library::P_EXC_PINS_LIVE,
                     static_cast<u64>(layout->gpr_pins_live)},
                    {baseline_template_library::P_SERVICE, helper}});
                for (u32 i = 0; i < 8; ++i) {
                    bindings.push_back({baseline_template_library::P_EXC_GPR_OFFSET + i,
                                        C::native_gpr_pin_hreg[i]});
                    bindings.push_back({baseline_template_library::P_EXC_GPR_OFFSET + 16 + i,
                                        static_cast<u64>(layout->reg[i])});
                }
                bind_clock(bindings, false);
            };
            const auto bind_irq_exit = [&](std::vector<native_ci::parameter> &bindings) {
                bind_service(bindings, reinterpret_cast<u64>(&baseline_irq_boundary));
                bindings.insert(bindings.end(), {
                    {baseline_template_library::P_GATE_PIN, static_cast<u64>(layout->pin_intr)},
                    {baseline_template_library::P_GATE_IF, static_cast<u64>(layout->f_if)},
                    {baseline_template_library::P_GATE_NBP, static_cast<u64>(layout->nbp)},
                    {baseline_template_library::P_GATE_NBCI, static_cast<u64>(layout->nbci)},
                    {baseline_template_library::P_VIRTUAL_END, static_cast<u64>(layout->vbe)},
                    {baseline_template_library::P_FORCED_BOUNDARY,
                     static_cast<u64>(layout->host_dispatch_forced_boundary)}});
                bind_clock(bindings, true);
            };
            if ((cell.prefix_cycles & C::decoded_cell_shadow_successor) && layout &&
                !C::decoded_cell_starts_interrupt_shadow(cell) && n + 1 < artifact.icount) {
                if (artifact.region) {
                    error = "Copied shadow successor inside a CFG region";
                    return false;
                }
                u64 through{};
                for (u32 i = 0; i <= n; ++i) through += artifact.cells[i].modeled_cycles;
                std::vector<native_ci::parameter> bindings;
                bind_irq_exit(bindings);
                bindings.insert(bindings.end(), {
                    {baseline_template_library::P_GATE_EIP, next_offset},
                    {baseline_template_library::P_EIP_BASE, eip_base},
                    {baseline_template_library::P_GATE_EIP_SLOT, static_cast<u64>(layout->eip)},
                    {baseline_template_library::P_GATE_CYCLES, through}});
                result.wrap_next(library.shadow_gate, std::move(bindings));
            }
            const auto bind_checked = [&] {
                if (checked_bound) return;
                checked_bound = true;
                using L = baseline_template_library;
                std::vector<native_ci::parameter> offers;
                bind_clock(offers, true);
                offers.insert(offers.end(), {
                    {L::P_EXC_PREFIX, local_prefix},
                    {L::P_CHECKED_SERVICE, reinterpret_cast<u64>(&baseline_checked_access)},
                    {L::P_SELF_WRITTEN, static_cast<u64>(layout->checked_self_invalidated)},
                    {L::P_GATE_EIP, next_offset},
                    {L::P_EIP_BASE, eip_base},
                    {L::P_GATE_CYCLES, local_prefix + cell.modeled_cycles},
                    {L::P_GATE_NBP, static_cast<u64>(layout->nbp)},
                    {L::P_GATE_NBCI, static_cast<u64>(layout->nbci)},
                    {L::P_VIRTUAL_END, static_cast<u64>(layout->vbe)},
                    {L::P_FORCED_BOUNDARY,
                     static_cast<u64>(layout->host_dispatch_forced_boundary)},
                    {L::P_RETURN_REG, baseline_host_register(X86_JIT_HR_RET)}});
                const u8 group = static_cast<u8>((cell.modrm >> 3) & 7);
                const bool transfer = cell.opcode == 0x0f
                    ? cell.opcode2 >= 0x80 && cell.opcode2 <= 0x8f
                    : (cell.opcode >= 0x70 && cell.opcode <= 0x7f) ||
                      (cell.opcode >= 0xe0 && cell.opcode <= 0xe3) || cell.opcode == 0xe8 ||
                      cell.opcode == 0xe9 || cell.opcode == 0xeb || cell.opcode == 0xc2 ||
                      cell.opcode == 0xc3 ||
                      (cell.opcode == 0xff && cell.has_modrm && (group == 2 || group == 4));
                const u8 mode = static_cast<u8>(3 | (transfer ? 4 : 0));
                result.check_next([mode](const native_ci::instruction_template &raw,
                                         std::string &failure) {
                    return baseline_checked_variant(raw, mode, failure);
                }, std::move(offers));
            };
            const auto bind_general_segment = [&](std::vector<native_ci::parameter> &bindings,
                                                  u32 segment, u64 valid, u64 ed, u64 db,
                                                  u64 writable, bool write, bool rep_string) {
                using L = baseline_template_library;
                const i64 descriptor = layout->segd +
                    static_cast<i64>(segment) * layout->segd_stride;
                const bool vm = key_pm && (key_mode & 4);
                bindings.insert(bindings.end(), {
                    {valid, static_cast<u64>(descriptor + layout->sg_valid)},
                    {ed, static_cast<u64>(descriptor + layout->sg_ed)},
                    {db, static_cast<u64>(descriptor + layout->sg_db)}});
                if (!write) return;
                bindings.push_back({writable, static_cast<u64>(descriptor +
                    (key_pm && !vm ? layout->sg_wr : layout->sg_valid))});
                std::vector<native_ci::parameter> arm;
                bind_exception_arm(arm, rep_string
                    ? reinterpret_cast<u64>(&baseline_raise_string_fault<13>)
                    : reinterpret_cast<u64>(&baseline_raise_fault<13>), L::P_WR_FAULT);
                bindings.insert(bindings.end(), arm.begin(), arm.end());
            };
            const auto admit_raw_stack = [&](bool write) {
                if (!build_state) {
                    error = "Stack stencil requires a production native state";
                    return false;
                }
                const bool checked_memory = artifact.checked_memory ||
                    checked_write_cell(artifact.checked_memory_cells, artifact.ci_cell(n));
                const bool checked_write = write &&
                    (checked_memory || artifact.checked_write_all ||
                     checked_write_cell(artifact.checked_write_cells, artifact.ci_cell(n)));
                // CPL 1 and 2 are supervisor accesses for paging, with #AC impossible below CPL 3.
                if (checked_memory || checked_write) bind_checked();
                if (segmented_cell) {
                    // Stack accesses move SP alone with a 16-bit SS.
                    const u64 ordinary = (C::NSM_SEG0 << SEG_SS) |
                        (write ? C::NSM_SEGW0 << SEG_SS : 0);
                    const u64 expand_down = (C::NSM_ED0 << SEG_SS) |
                        (write ? C::NSM_EDW0 << SEG_SS : 0);
                    const u64 shape = general_cell                          ? 0
                        : (artifact.snap_mask & ordinary) == ordinary       ? ordinary
                        : (artifact.snap_mask & expand_down) == expand_down ? expand_down : 0;
                    const bool ss32 = (artifact.snap_mask & C::NSM_SS32) != 0;
                    if ((!shape && !general_cell) || !(artifact.snap_mask & C::NSM_AC_OFF)) {
                        error = "Stack stencil requires an SS SEG0 or ED0 alignment-safe snapshot";
                        return false;
                    }
                    if (!stack_bound) {
                        stack_bound = true;
                        using L = baseline_template_library;
                        const i64 descriptor = layout->segd +
                            static_cast<i64>(SEG_SS) * layout->segd_stride;
                        const bool ed = shape == expand_down;
                        std::vector<native_ci::parameter> bindings{
                            {L::P_SS_LIMIT, static_cast<u64>(descriptor + layout->sg_limit)},
                            {L::P_SS_BASE, static_cast<u64>(descriptor + layout->sg_base)},
                            {L::P_SS_COMPARE, ed ? 9u : 16u},
                            {L::P_SS_CONDITION, ed ? 9u : 8u},
                            {L::P_SS_WIDTH, ss32 ? 31u : 15u}};
                        bind_exception_arm(bindings,
                            reinterpret_cast<u64>(&baseline_raise_fault<12>), L::P_SS_FAULT);
                        if (general_cell)
                            bind_general_segment(bindings, SEG_SS, L::P_SS_VALID, L::P_SS_ED,
                                                 L::P_SS_DB, L::P_SS_WR, write, false);
                        result.bind_next(std::move(bindings));
                    }
                    artifact.required_mask |= shape | C::NSM_AC_OFF | C::NSM_HOST_MMU |
                        (ss32 ? C::NSM_SS32 : C::NSM_SS16);
                    return true;
                }
                const u64 flat = C::NSM_FLAT0 << SEG_SS;
                const u64 flat_write = C::NSM_FLATW0 << SEG_SS;
                if (!(artifact.snap_mask & C::NSM_SS32) ||
                    !(artifact.snap_mask & flat) ||
                    (write && !(artifact.snap_mask & flat_write)) ||
                    !(artifact.snap_mask & C::NSM_AC_OFF)) {
                    error = "Stack stencil requires a flat 32-bit alignment-safe snapshot";
                    return false;
                }
                artifact.required_mask |= C::NSM_SS32 | C::NSM_AC_OFF |
                    C::NSM_HOST_MMU | flat;
                if (write) artifact.required_mask |= flat_write;
                return true;
            };
            const auto raw_operand_admissible = [&](bool write, u32 segment) {
                if (!build_state || !(artifact.snap_mask & C::NSM_AC_OFF)) return false;
                const u64 flat = C::NSM_FLAT0 << segment;
                const u64 flat_write = C::NSM_FLATW0 << segment;
                const u64 ordinary = (C::NSM_SEG0 << segment) |
                    (write ? C::NSM_SEGW0 << segment : 0);
                const u64 expand_down = (C::NSM_ED0 << segment) |
                    (write ? C::NSM_EDW0 << segment : 0);
                if (segmented_cell && segment == operand_segment)
                    return (artifact.snap_mask & ordinary) == ordinary ||
                           (artifact.snap_mask & expand_down) == expand_down;
                return (artifact.snap_mask & flat) &&
                       (!write || (artifact.snap_mask & flat_write));
            };
            const auto admit_raw_memory = [&](bool write, u32 segment, bool &direct,
                                              bool destination = false, bool linear = false) {
                if (!build_state) {
                    error = "Memory stencil requires a production native state";
                    return false;
                }
                const bool checked_memory = artifact.checked_memory ||
                    checked_write_cell(artifact.checked_memory_cells, artifact.ci_cell(n));
                const bool checked_write = write &&
                    (checked_memory || artifact.checked_write_all ||
                     checked_write_cell(artifact.checked_write_cells, artifact.ci_cell(n)));
                const u8 cpl = static_cast<u8>((artifact.key.mode >> 3) & 3);
                if (checked_memory || checked_write) bind_checked();
                const u64 flat = C::NSM_FLAT0 << segment;
                const u64 flat_write = C::NSM_FLATW0 << segment;
                const u64 ordinary = (C::NSM_SEG0 << segment) |
                    (write ? C::NSM_SEGW0 << segment : 0);
                const u64 expand_down = (C::NSM_ED0 << segment) |
                    (write ? C::NSM_EDW0 << segment : 0);
                const bool is_flat = (artifact.snap_mask & flat) &&
                    (!write || (artifact.snap_mask & flat_write));
                const bool checked = !linear && segmented_cell &&
                    (destination || segment == operand_segment);
                const bool general = checked && general_cell;
                const u64 shape = !checked || general                   ? 0
                    : (artifact.snap_mask & ordinary) == ordinary       ? ordinary
                    : (artifact.snap_mask & expand_down) == expand_down ? expand_down : 0;
                if ((linear ? false : checked ? !shape && !general : !is_flat) ||
                    !(artifact.snap_mask & C::NSM_AC_OFF)) {
                    if (checked && !general && (artifact.snap_mask & C::NSM_AC_OFF))
                        general_retry = n;
                    error = "Memory stencil requires a flat, SEG0 or ED0 alignment-safe snapshot";
                    return false;
                }
                bool &bound = destination ? destination_bound : operand_bound;
                if ((shape || general) && !bound) {
                    bound = true;
                    using L = baseline_template_library;
                    const i64 descriptor = layout->segd +
                        static_cast<i64>(segment) * layout->segd_stride;
                    const bool ed = shape == expand_down;
                    std::vector<native_ci::parameter> bindings{
                        {destination ? L::P_ES_LIMIT : L::P_SEG_LIMIT,
                         static_cast<u64>(descriptor + layout->sg_limit)},
                        {destination ? L::P_ES_BASE : L::P_SEG_BASE,
                         static_cast<u64>(descriptor + layout->sg_base)},
                        {destination ? L::P_ES_COMPARE : L::P_SEG_COMPARE, ed ? 9u : 30u},
                        {destination ? L::P_ES_CONDITION : L::P_SEG_CONDITION,
                         ed ? 9u : 8u}};
                    const bool rep_string = string_cell && cell.rep;
                    bind_exception_arm(bindings, segment == SEG_SS
                        ? (rep_string ? reinterpret_cast<u64>(&baseline_raise_string_fault<12>)
                                      : reinterpret_cast<u64>(&baseline_raise_fault<12>))
                        : (rep_string ? reinterpret_cast<u64>(&baseline_raise_string_fault<13>)
                                      : reinterpret_cast<u64>(&baseline_raise_fault<13>)),
                        destination ? L::P_ES_FAULT : L::P_SEG_FAULT);
                    if (general)
                        bind_general_segment(bindings, segment,
                            destination ? L::P_ES_VALID : L::P_SEG_VALID,
                            destination ? L::P_ES_ED : L::P_SEG_ED,
                            destination ? L::P_ES_DB : L::P_SEG_DB,
                            destination ? L::P_ES_WR : L::P_SEG_WR, write, rep_string);
                    result.bind_next(std::move(bindings));
                }
                direct = !write && build_state->el1_direct_read && cpl == 3 && !checked_bound;
                artifact.required_mask |= C::NSM_AC_OFF |
                    (general || linear ? 0 : shape ? shape : flat);
                if (write)
                    artifact.required_mask |= C::NSM_HOST_MMU |
                        (shape || general || linear ? 0 : flat_write);
                else artifact.required_mask |= direct ? C::NSM_EL1_DIRECT : C::NSM_HOST_MMU;
                return true;
            };
            const auto limit_offers = [&](bool branch) {
                using L = baseline_template_library;
                std::vector<native_ci::parameter> offers;
                bind_exception_arm(offers, reinterpret_cast<u64>(&baseline_raise_fault<13>));
                if (!branch)
                    std::erase_if(offers, [](const native_ci::parameter &bound) {
                        return bound.id == L::P_EXC_HELPER;
                    });
                offers.insert(offers.end(), {
                    {L::P_CS_LIMIT, static_cast<u64>(layout->segd + static_cast<i64>(SEG_CS) *
                                                      layout->segd_stride + layout->sg_limit)},
                    {L::P_FETCH_NEXT, next_offset},
                    {L::P_CS_WRAP, cs32 ? 0x10u : 0xfffu},
                    {L::P_MASK_WORD, static_cast<u64>(layout->nsm)},
                    {L::P_MASK_REG, baseline_host_register(X86_JIT_HR_MASK)},
                    {L::P_EIP, static_cast<u64>(layout->eip)},
                    {L::P_GATE_CYCLES, local_prefix + cell.modeled_cycles},
                    {L::P_VIRTUAL_END, static_cast<u64>(layout->vbe)},
                    {L::P_FORCED_BOUNDARY,
                     static_cast<u64>(layout->host_dispatch_forced_boundary)}});
                if (branch)
                    offers.push_back({L::P_SERVICE,
                                      reinterpret_cast<u64>(&baseline_post_fetch_fault)});
                return offers;
            };
            const bool near_branch = cell.has_modrm
                ? cell.opcode == 0xff && (((cell.modrm >> 3) & 7) == 2 ||
                                          ((cell.modrm >> 3) & 7) == 4)
                : (cell.opcode >= 0x70 && cell.opcode <= 0x7f) ||
                  (cell.opcode >= 0xe0 && cell.opcode <= 0xe3) || cell.opcode == 0xe8 ||
                  cell.opcode == 0xe9 || cell.opcode == 0xeb || cell.opcode == 0xc2 ||
                  cell.opcode == 0xc3 ||
                  (cell.opcode == 0x0f && cell.opcode2 >= 0x80 && cell.opcode2 <= 0x8f);
            const auto bind_x87_service = [&](std::vector<native_ci::parameter> &bindings,
                                              u64 service =
                                                  reinterpret_cast<u64>(&baseline_x87_exact))
                -> bool {
                using L = baseline_template_library;
                if (!result.has_service_thunk()) {
                    std::vector<native_ci::parameter> thunk;
                    bind_exception_arm(thunk, reinterpret_cast<u64>(&baseline_service),
                                       L::P_X87_SERVICE);
                    thunk.insert(thunk.end(), {
                        {L::P_SERVICE_ARTIFACT, reinterpret_cast<u64>(&artifact)},
                        {L::P_MASK_WORD, static_cast<u64>(layout->nsm)},
                        {L::P_MASK_REG, baseline_host_register(X86_JIT_HR_MASK)},
                        {L::P_BUDGET_REG, baseline_host_register(X86_JIT_HR_BUDGET)},
                        {L::P_SELF_WRITTEN,
                         static_cast<u64>(layout->checked_self_invalidated)},
                        {L::P_GATE_NBP, static_cast<u64>(layout->nbp)},
                        {L::P_GATE_NBCI, static_cast<u64>(layout->nbci)},
                        {L::P_VIRTUAL_END, static_cast<u64>(layout->vbe)},
                        {L::P_FORCED_BOUNDARY,
                         static_cast<u64>(layout->host_dispatch_forced_boundary)},
                        {L::P_RETURN_REG, baseline_host_register(X86_JIT_HR_RET)},
                        {L::P_FSW, static_cast<u64>(layout->fsw)},
                        {L::P_FTOP, static_cast<u64>(layout->ftop)},
                        {L::P_FTAG, static_cast<u64>(layout->ftag)},
                        {L::P_FWIDE, static_cast<u64>(layout->fwide)},
                        {L::P_FMMX_RAW, static_cast<u64>(layout->fmmx_raw_mask)}});
                    std::erase_if(thunk, [&](const native_ci::parameter &bound) {
                        return !library.service_thunk.has_parameter(bound.id);
                    });
                    if (!result.set_service_thunk(library.service_thunk, thunk, error))
                        return false;
                }
                if (checked_write_cell(artifact.checked_write_cells, artifact.ci_cell(n)))
                    artifact.cells[n].prefix_cycles |= C::decoded_cell_checked_write;
                const u32 site = static_cast<u32>(artifact.service_sites.size());
                artifact.service_sites.push_back({
                    .cell = &artifact.cells[n],
                    .service = reinterpret_cast<void (*)(C *, cell_t *, u32, u32, u64, u32,
                                                         u64)>(service),
                    .guest_offset = static_cast<u32>(cell_offset),
                    .prefix = static_cast<u32>(local_prefix),
                    .next_offset = static_cast<u32>(next_offset),
                    .gate_cycles = static_cast<u32>(local_prefix + cell.modeled_cycles),
                    .ci_cell = artifact.ci_cell(n)});
                bindings.push_back({L::P_SERVICE_SITE, site});
                bindings.push_back({L::P_EIP_BASE, artifact.region
                    ? 8u : baseline_host_register(X86_JIT_HR_PC)});
                bindings.insert(bindings.end(), {
                    {L::P_MASK_WORD, static_cast<u64>(layout->nsm)},
                    {L::P_MASK_REG, baseline_host_register(X86_JIT_HR_MASK)},
                    {L::P_BUDGET_REG, baseline_host_register(X86_JIT_HR_BUDGET)},
                    {L::P_SELF_WRITTEN, static_cast<u64>(layout->checked_self_invalidated)},
                    {L::P_GATE_EIP, next_offset},
                    {L::P_GATE_CYCLES, local_prefix + cell.modeled_cycles},
                    {L::P_GATE_NBP, static_cast<u64>(layout->nbp)},
                    {L::P_GATE_NBCI, static_cast<u64>(layout->nbci)},
                    {L::P_VIRTUAL_END, static_cast<u64>(layout->vbe)},
                    {L::P_FORCED_BOUNDARY,
                     static_cast<u64>(layout->host_dispatch_forced_boundary)},
                    {L::P_RETURN_REG, baseline_host_register(X86_JIT_HR_RET)}});
                return true;
            };
            const bool deferred_fetch = cell.exec == &C::cached_deferred_fetch;
            if (layout && segmented_cell && !deferred_fetch)
                result.offer_next(limit_offers(near_branch));
            const u32 x87_memory = [&] {
                const u32 form = layout && artifact.snap_x87mode == 2
                    ? baseline_x87_memory_form(cell) : baseline_template_library::X87_FORMS;
                using L = baseline_template_library;
                return form < L::X87_FORMS &&
                               raw_operand_admissible(baseline_x87_memory_write(form),
                                                      operand_segment)
                    ? form : L::X87_FORMS;
            }();
            const auto simd = [&] {
                auto shape = layout ? baseline_simd_form(cell, cs32, *layout)
                                    : baseline_simd_shape{};
                // MXCSR reads and writes
                if (build_state && build_state->sse_fast && cell.opcode == 0x0f &&
                    cell.opcode2 == 0xae && (((cell.modrm >> 3) & 7) == 2 || ((cell.modrm >> 3) & 7) == 3))
                    shape = {};
                if (shape.memory && !raw_operand_admissible(shape.write, operand_segment))
                    shape = {};
                return shape;
            }();
            if (deferred_fetch) {
                if (!layout || artifact.region || n + 1 != artifact.icount ||
                    !build_state->continuation_target_offset) {
                    error = "Copied deferred fetch outside a linear owner's tail";
                    return false;
                }
                using L = baseline_template_library;
                std::vector<native_ci::parameter> bindings;
                bind_exception_arm(bindings, reinterpret_cast<u64>(&baseline_deferred_fetch),
                                   L::P_SERVICE);
                bindings.insert(bindings.end(), {
                    {L::P_DEFERRED_OWNER,
                     reinterpret_cast<u64>(&artifact.host_dispatch_owner_cell)},
                    {L::P_DEFERRED_INDEX, n},
                    {L::P_CONTINUATION, build_state->continuation_target_offset}});
                appended = result.append(library.deferred_fetch, bindings, error);
#include "baseline_x87_simd_admission.inc"
#include "baseline_status_admission.inc"
#include "baseline_control_admission.inc"
#include "baseline_system_admission.inc"
#include "baseline_port_string_admission.inc"
#include "baseline_stack_admission.inc"
#include "baseline_register_move_admission.inc"
#include "baseline_alu_admission.inc"
#include "baseline_segment_admission.inc"
#include "baseline_alu_shift_admission.inc"
#include "baseline_memory_move_admission.inc"
            } else {
                if (build_state) {
                    const u16 opcode = cell.opcode == 0x0f
                        ? static_cast<u16>(0x100u | cell.opcode2)
                        : static_cast<u16>(cell.opcode);
                    build_state->baseline_unsupported_opcode[opcode]++;
                }
                char detail[128];
                snprintf(detail, sizeof detail,
                         "Decoded cell has no hand-written register stencil: "
                         "op=%02x%s%02x sub=%u %s o%u a%u%s%s",
                         cell.opcode, cell.opcode == 0x0f ? "/" : "",
                         cell.opcode == 0x0f ? cell.opcode2 : 0u,
                         static_cast<u32>((cell.modrm >> 3) & 7),
                         !cell.has_modrm ? "nomodrm" : cell.ea.is_reg ? "reg" : "mem",
                         cell.osize32 ? 32u : 16u, cell.asize32 ? 32u : 16u,
                         cell.rep ? " rep" : "", cell.has_lock ? " lock" : "");
                error = detail;
                return false;
            }
            if (!appended) {
                if (error.empty()) error = "Copied baseline cell append failed";
                return false;
            }
            if (layout && cs_limited && !terminal_eip_written) {
                auto offers = limit_offers(false);
                offers.push_back({baseline_template_library::P_SERVICE,
                                  reinterpret_cast<u64>(&baseline_post_fetch_fault)});
                const auto &check = library.fetch_check[cs32];
                std::vector<native_ci::parameter> bindings;
                for (const auto &offer : offers)
                    if (check.has_parameter(offer.id) &&
                        std::none_of(bindings.begin(), bindings.end(),
                                     [&](const native_ci::parameter &bound) {
                                         return bound.id == offer.id;
                                     }))
                        bindings.push_back(offer);
                result.fall_through_next();
                if (!result.append_control(check, bindings, error)) return false;
            }
            if (layout && artifact.region && region_terminal &&
                !append_baseline_region_control(
                    artifact, artifact.region->sites[n].block, result, suffix_edges,
                    graph_edges, control_falls_through, *layout, !terminal_eip_written,
                    build_state && build_state->dynamic_timing,
                    build_state && build_state->wait_loops_idle &&
                        (!build_state->dynamic_timing || build_state->dynamic_charges), error,
                    build_state ? &build_state->baseline_host_conditions : nullptr)) {
                if (error.empty()) error = "Copied CFG control append failed";
                return false;
            }
        }
        for (u32 n = 0; n < artifact.icount; ++n)
            if (artifact.landing_checks[n] & baseline_template_library::LANDS_HOST_NZCV)
                for (u32 k = nzcv_from[n]; k < n; ++k)
                    artifact.landing_checks[k] |= baseline_template_library::LANDS_HOST_NZCV;
        if (layout) {
            if (artifact.region) {
                const std::array suffix_bindings{
                    native_ci::parameter{baseline_template_library::P_CYCLES,
                                         static_cast<u64>(layout->cycles)},
                    native_ci::parameter{baseline_template_library::P_CLOCK_BIAS,
                                         static_cast<u64>(layout->clock_bias)},
                    native_ci::parameter{baseline_template_library::P_DEADLINE,
                                         static_cast<u64>(layout->ccdl)},
                    native_ci::parameter{baseline_template_library::P_APERTURE,
                                         static_cast<u64>(layout->host_dispatch_aperture)},
                    native_ci::parameter{baseline_template_library::P_FORCED_BOUNDARY,
                                         static_cast<u64>(layout->host_dispatch_forced_boundary)},
                    native_ci::parameter{baseline_template_library::P_VIRTUAL_END,
                                         static_cast<u64>(layout->vbe)}};
                if (control_falls_through) result.fall_through_next();
                const bool dynamic = build_state && build_state->dynamic_timing;
                const std::array dynamic_bindings{
                    native_ci::parameter{baseline_template_library::P_APERTURE,
                                         static_cast<u64>(layout->host_dispatch_aperture)}};
                std::vector<native_ci::parameter> sync_bindings(suffix_bindings.begin(),
                                                                suffix_bindings.end());
                append_sync_bindings(sync_bindings, *layout);
                if (!(artifact.synchronous_exit
                          ? result.append_suffix(dynamic ? library.region_suffix_sync_dynamic
                                                        : library.region_suffix_sync,
                                                 sync_bindings, error)
                          : dynamic
                          ? result.append_suffix(library.region_suffix_dynamic, dynamic_bindings,
                                                 error)
                          : result.append_suffix(library.region_suffix, suffix_bindings, error)))
                    return false;
                for (const auto &[node, edge] : suffix_edges)
                    if (!result.link_edge_to_suffix(node, edge, false, error)) return false;
                for (const auto &link : graph_edges)
                    if (!result.link_edge(link.node, link.edge, result.guest_body(
                                              artifact.region->blocks[link.block].first),
                                          false, error)) return false;
                return true;
            }
            const auto &last = artifact.cells[artifact.icount - 1];
            const u64 byte_span = static_cast<u64>(last.pc_offset) + last.length;
            const bool large_sum = artifact.modeled_sum >= 4096;
            const std::array suffix_bindings{
                native_ci::parameter{baseline_template_library::P_BLOCK_BYTES,
                                     terminal_eip_written ? 0 : byte_span},
                native_ci::parameter{baseline_template_library::P_MODELED_SUM,
                                     artifact.modeled_sum},
                native_ci::parameter{baseline_template_library::P_CYCLES,
                                     static_cast<u64>(layout->cycles)},
                native_ci::parameter{baseline_template_library::P_CLOCK_BIAS,
                                     static_cast<u64>(layout->clock_bias)},
                native_ci::parameter{baseline_template_library::P_DEADLINE,
                                     static_cast<u64>(layout->ccdl)},
                native_ci::parameter{baseline_template_library::P_APERTURE,
                                     static_cast<u64>(layout->host_dispatch_aperture)},
                native_ci::parameter{baseline_template_library::P_FORCED_BOUNDARY,
                                     static_cast<u64>(layout->host_dispatch_forced_boundary)},
                native_ci::parameter{baseline_template_library::P_VIRTUAL_END,
                                     static_cast<u64>(layout->vbe)}};
            std::vector<native_ci::parameter> sync_bindings(suffix_bindings.begin(),
                                                            suffix_bindings.end());
            append_sync_bindings(sync_bindings, *layout);
            const bool gated =
                (last.prefix_cycles & C::decoded_cell_shadow_successor) &&
                !C::decoded_cell_starts_interrupt_shadow(last);
            std::vector<native_ci::parameter> gate_bindings;
            if (gated) {
                gate_bindings.assign(suffix_bindings.begin(), suffix_bindings.end());
                gate_bindings.insert(gate_bindings.end(), {
                    {baseline_template_library::P_EIP, static_cast<u64>(layout->eip)},
                    {baseline_template_library::P_EXC_NZCV, static_cast<u64>(layout->f_nzcv)},
                    {baseline_template_library::P_EXC_PA, static_cast<u64>(layout->f_pa)},
                    {baseline_template_library::P_EXC_PINS_LIVE,
                     static_cast<u64>(layout->gpr_pins_live)},
                    {baseline_template_library::P_SERVICE,
                     reinterpret_cast<u64>(&baseline_irq_boundary)},
                    {baseline_template_library::P_GATE_PIN, static_cast<u64>(layout->pin_intr)},
                    {baseline_template_library::P_GATE_IF, static_cast<u64>(layout->f_if)},
                    {baseline_template_library::P_GATE_NBP, static_cast<u64>(layout->nbp)},
                    {baseline_template_library::P_GATE_NBCI, static_cast<u64>(layout->nbci)},
                    {baseline_template_library::P_MASTER, static_cast<u64>(layout->ccmc)}});
                for (u32 i = 0; i < 8; ++i) {
                    gate_bindings.push_back({baseline_template_library::P_EXC_GPR_OFFSET + i,
                                             C::native_gpr_pin_hreg[i]});
                    gate_bindings.push_back({baseline_template_library::P_EXC_GPR_OFFSET + 16 + i,
                                             static_cast<u64>(layout->reg[i])});
                }
            }
            result.fall_through_next();
            const bool dynamic = build_state && build_state->dynamic_timing;
            const std::array dynamic_bindings{
                native_ci::parameter{baseline_template_library::P_BLOCK_BYTES,
                                     terminal_eip_written ? 0 : byte_span},
                native_ci::parameter{baseline_template_library::P_MODELED_SUM,
                                     artifact.modeled_sum},
                native_ci::parameter{baseline_template_library::P_APERTURE,
                                     static_cast<u64>(layout->host_dispatch_aperture)}};
            const bool plain = !gated && !artifact.synchronous_exit && !artifact.mutates_mask;
            const bool self_loop = plain &&
                C::decoded_block_self_loop(artifact.cells.data(), artifact.icount);
            const bool wait_loop = self_loop && build_state && wait_loop_idles(build_state, artifact);
            const bool wait_cycle = plain && !self_loop && build_state &&
                                    wait_cycle_idles(build_state, artifact);
            if (wait_loop || wait_cycle) {
                note_block_wait(artifact, wait_loop ? "loop" : "cycle", "copied");
                using lib = baseline_template_library;
                std::vector<native_ci::parameter> wait_bindings(suffix_bindings.begin(),
                                                                suffix_bindings.end());
                const u32 target = static_cast<u32>(artifact.dbg_eip) +
                                   static_cast<u32>(wait_cycle ? artifact.wait_cycle_delta : 0);
                wait_bindings.insert(wait_bindings.end(), {
                    {lib::P_LOOP_CS_BASE, static_cast<u64>(layout->segd + SEG_CS * layout->segd_stride +
                                                           layout->sg_base)},
                    {lib::P_LOOP_LINEAR, target}});
                if (wait_cycle)
                    wait_bindings.insert(wait_bindings.end(), {
                        {lib::P_WAIT_CYCLE_FROM, static_cast<u64>(layout->wait_cycle_from)},
                        {lib::P_WAIT_CYCLE_BUDGET, static_cast<u64>(layout->wait_cycle_budget)},
                        {lib::P_WAIT_DELTA, static_cast<u32>(artifact.wait_cycle_delta)}});
                if (dynamic) {
                    if (wait_loop)
                        wait_bindings.push_back({lib::P_WAIT_LOOP_CYCLES,
                                                 static_cast<u64>(layout->wait_loop_cycles)});
                    wait_bindings.insert(wait_bindings.end(), {
                        {lib::P_WAIT_PARK, wait_cycle && artifact.wait_cycle_window ? 2u : 1u},
                        {lib::P_WAIT_PARKED, static_cast<u64>(layout->wait_parked)}});
                } else {
                    wait_bindings.insert(wait_bindings.end(), {
                        {lib::P_WAIT_COST, artifact.modeled_sum +
                                               (wait_cycle ? artifact.wait_cycle_cost : 0)},
                        {lib::P_WAIT_IDLE_TICKS, static_cast<u64>(layout->wait_idle_ticks)},
                        {lib::P_WAIT_IDLES, static_cast<u64>(layout->wait_idles)}});
                }
                return result.append_suffix(
                    (wait_cycle ? library.suffix_wait_cycle : library.suffix_wait_loop)[dynamic][large_sum],
                    wait_bindings, error);
            }
            const u32 written = terminal_eip_written ? 1 : 0;
            if (self_loop) {
                const bool checkpoint = build_state && build_state->dynamic_timing;
                std::vector<native_ci::parameter> loop_bindings;
                if (dynamic) loop_bindings.assign(dynamic_bindings.begin() + written, dynamic_bindings.end());
                else loop_bindings.assign(suffix_bindings.begin() + written, suffix_bindings.end());
                loop_bindings.insert(loop_bindings.end(), {
                    {baseline_template_library::P_LOOP_CS_BASE,
                     static_cast<u64>(layout->segd + SEG_CS * layout->segd_stride +
                                      layout->sg_base)},
                    {baseline_template_library::P_LOOP_LINEAR, artifact.dbg_eip}});
                return result.append_suffix(dynamic ? library.suffix_loop_dynamic[written][large_sum]
                                                   : library.suffix_loop[written][checkpoint][large_sum],
                                            loop_bindings, error) &&
                       result.link_suffix_to_entry(
                           dynamic ? library.suffix_loop_dynamic_back[written][large_sum]
                                  : library.suffix_loop_back[written][checkpoint][large_sum], error);
            }
            const bool suffix_ok = gated
                ? result.append_suffix(artifact.synchronous_exit
                                           ? library.suffix_gate_exit[large_sum]
                                           : library.suffix_gate[large_sum],
                                       gate_bindings, error)
                : artifact.synchronous_exit
                ? result.append_suffix(dynamic ? library.suffix_sync_dynamic[large_sum]
                                              : library.suffix_sync[large_sum],
                                       sync_bindings, error)
                : dynamic
                ? result.append_suffix(library.suffix_dynamic[written][large_sum],
                                       std::span(dynamic_bindings).subspan(written), error)
                : result.append_suffix(library.suffix[written][large_sum],
                                       std::span(suffix_bindings).subspan(written), error);
            if (!suffix_ok) return false;
        }
        return true;
    }

    static bool build_baseline_register_image(
        native_block &artifact, native_ci::sequence &image, std::string &error,
        state *build_state = nullptr) {
        std::vector<bool> general_cells;
        for (;;) {
            u32 retry = UINT32_MAX;
            artifact.service_sites.clear();
            if (build_baseline_register_image_once(artifact, image, error, build_state,
                                                   general_cells, retry)) {
                if (std::none_of(artifact.landing_checks.begin(), artifact.landing_checks.end(),
                                 [](u8 takes) { return takes != 0; }))
                    artifact.landing_checks.clear();
                return true;
            }
            if (retry >= artifact.icount || (retry < general_cells.size() && general_cells[retry]))
                return false;
            general_cells.resize(artifact.icount);
            general_cells[retry] = true;
        }
    }
