    case UOP_FPGEN_EXT:
        moves_ext = regs.IRC & 0xFFFF;
        prefetch_stage_program_fetch();
        break;

    case UOP_FPGEN_DISPATCH: {
        const u32 subop = (moves_ext >> 13) & 7;
        const auto kind = ins->ea[0].kind;
        auto write_group = [&]() -> i32 {
            switch (kind) {
                case M68x::AM_address_register_indirect: return 0;
                case M68x::AM_address_register_indirect_with_postincrement: return 1;
                case M68x::AM_address_register_indirect_with_predecrement: return 2;
                case M68x::AM_address_register_indirect_with_displacement: return 3;
                case M68x::AM_address_register_indirect_with_index: return 4;
                case M68x::AM_absolute_long_data: return 5;
                case M68x::AM_program_counter_with_displacement: return 6;
                default: return -1;
            }
        };
        if (subop == 3) {
            if constexpr (cpu_traits<cpukind>::table_timing) pending_cycle_charge += 12;
            if (kind == M68x::AM_data_register_direct || kind == M68x::AM_address_register_direct) break;
            const u32 dst_format = (moves_ext >> 10) & 7;
            const u32 width = (dst_format == 6) ? 0u : (dst_format == 4) ? 1u :
                              (dst_format == 0 || dst_format == 1)                   ? 2u : 3u;
            const i32 group = write_group();
            if (width < 3 && group >= 0) uop_pc = SEQ_FPGEN_WR[group][width][0];
            else if (group >= 0) {
                // Wide destination formats: Extended 2, Packed 3/7, Double 5.
                const u32 fc = (dst_format == 2) ? 0u : (dst_format == 5) ? 2u : 1u;
                uop_pc = SEQ_FPGEN_WR_WIDE[group][fc];
            }
            break;
        }
        if (subop == 4) {
            if constexpr (cpu_traits<cpukind>::table_timing) pending_cycle_charge += 10;
            if (kind == M68x::AM_data_register_direct || kind == M68x::AM_address_register_direct) break;
            u32 group;
            switch (kind) {
                case M68x::AM_address_register_indirect: group = 0; break;
                case M68x::AM_address_register_indirect_with_postincrement: group = 1; break;
                case M68x::AM_address_register_indirect_with_predecrement: group = 2; break;
                case M68x::AM_address_register_indirect_with_displacement: group = 3; break;
                case M68x::AM_address_register_indirect_with_index: group = 4; break;
                case M68x::AM_absolute_short_data: group = 5; break;
                case M68x::AM_absolute_long_data: group = 6; break;
                case M68x::AM_program_counter_with_displacement: group = 7; break;
                case M68x::AM_program_counter_with_index: group = 8; break;
                default: group = 9; break;
            }
            const u32 reg_mask = (moves_ext >> 10) & 7;
            const u32 count = ((reg_mask & 4) ? 1u : 0u) + ((reg_mask & 2) ? 1u : 0u) + ((reg_mask & 1) ? 1u : 0u);
            if (count != 0) uop_pc = SEQ_FPGEN_CTRL_RD[group][count - 1];
            break;
        }
        if (subop == 5) {
            if constexpr (cpu_traits<cpukind>::table_timing) pending_cycle_charge += 10;
            if (kind == M68x::AM_data_register_direct || kind == M68x::AM_address_register_direct) break;
            const i32 group = write_group();
            const u32 reg_mask = (moves_ext >> 10) & 7;
            const u32 count = ((reg_mask & 4) ? 1u : 0u) + ((reg_mask & 2) ? 1u : 0u) + ((reg_mask & 1) ? 1u : 0u);
            if (group >= 0 && count != 0) uop_pc = SEQ_FPGEN_WR[group][2][count - 1];
            break;
        }
        if (subop == 6 || subop == 7) {
            // FMOVEM FP data registers
            const u32 wr = (subop == 7) ? 1u : 0u;
            const u32 count = static_cast<u32>(__builtin_popcount(moves_ext & 0xFF));
            switch (kind) {
                case M68x::AM_address_register_indirect: uop_pc = SEQ_FPGEN_FPE_LOOP[wr][0]; break;
                case M68x::AM_address_register_indirect_with_postincrement: uop_pc = SEQ_FPGEN_FPE_LOOP[wr][1]; break;
                case M68x::AM_address_register_indirect_with_predecrement: uop_pc = SEQ_FPGEN_FPE_LOOP[wr][2]; break;
                case M68x::AM_address_register_indirect_with_displacement: uop_pc = SEQ_FPGEN_FPE_LOOP[wr][3]; break;
                case M68x::AM_immediate: if (!wr) uop_pc = SEQ_FPGEN_FPE_LOOP[0][4]; break;
                case M68x::AM_address_register_indirect_with_index: if (!wr) uop_pc = SEQ_FPGEN_FPE_UNROLL[0][0][count]; break;
                case M68x::AM_absolute_long_data: uop_pc = SEQ_FPGEN_FPE_UNROLL[wr][1][count]; break;
                case M68x::AM_program_counter_with_displacement: if (!wr) uop_pc = SEQ_FPGEN_FPE_UNROLL[0][2][count]; break;
                case M68x::AM_program_counter_with_index: if (!wr) uop_pc = SEQ_FPGEN_FPE_UNROLL[0][3][count]; break;
                default: break;
            }
            break;
        }
        if (subop != 0 && subop != 2) break;
        const u32 rm = (moves_ext >> 14) & 1;
        const u32 src = (moves_ext >> 10) & 7;
        // Register source or FMOVECR: neither ever touches the bus.
        if (!rm || src == 7) break;
        // Extended(2)/Packed(3)/Double(5): 12/12/8-byte memory formats, supported for the
        // indirect-family EA kinds only ((An)/(An)+/-(An) -- see SEQ_FPGEN_RD_WIDE's doc in
        // m680x0.h). Checked before the Dn-direct/generic-width paths below since those
        // fields are otherwise illegal combinations anyway (Musashi has no Dn-direct case
        // for these formats either).
        if (src == 2 || src == 3 || src == 5) {
            i32 kind_idx = -1;
            if (kind == M68x::AM_address_register_indirect) kind_idx = 0;
            else if (kind == M68x::AM_address_register_indirect_with_postincrement) kind_idx = 1;
            else if (kind == M68x::AM_address_register_indirect_with_predecrement) kind_idx = 2;
            if (kind_idx >= 0) {
                const u32 fmt_idx = (src == 2) ? 0u : (src == 3) ? 1u : 2u;
                uop_pc = SEQ_FPGEN_RD_WIDE[kind_idx][fmt_idx];
                break;
            }
            i32 at_idx = -1;
            if (kind == M68x::AM_address_register_indirect_with_displacement) at_idx = 0;
            else if (kind == M68x::AM_address_register_indirect_with_index) at_idx = 1;
            else if (kind == M68x::AM_absolute_short_data) at_idx = 2;
            else if (kind == M68x::AM_absolute_long_data) at_idx = 3;
            else if (kind == M68x::AM_program_counter_with_displacement) at_idx = 4;
            else if (kind == M68x::AM_program_counter_with_index) at_idx = 5;
            if (at_idx >= 0) {
                const u32 fmt_idx = (src == 2) ? 0u : (src == 3) ? 1u : 2u;
                uop_pc = SEQ_FPGEN_RD_WIDE_AT[at_idx][fmt_idx];
                break;
            }
        }
        // src 0/1=Long/Single(4B), 4=Word(2B), 6=Byte(1B)
        const u32 sz = (src == 6) ? 1 : (src == 4) ? 2 : 4;
        if (kind == M68x::AM_data_register_direct) {
            // mode-0: no bus cycle.
            state.op[0].val = get_dr(ins->ea[0].reg, sz);
            break;
        }
        u32 group;
        switch (kind) {
            case M68x::AM_address_register_indirect: group = 0; break;
            case M68x::AM_address_register_indirect_with_postincrement: group = 1; break;
            case M68x::AM_address_register_indirect_with_predecrement: group = 2; break;
            case M68x::AM_address_register_indirect_with_displacement: group = 3; break;
            case M68x::AM_address_register_indirect_with_index: group = 4; break;
            case M68x::AM_absolute_short_data: group = 5; break;
            case M68x::AM_absolute_long_data: group = 6; break;
            case M68x::AM_program_counter_with_displacement: group = 7; break;
            case M68x::AM_program_counter_with_index: group = 8; break;
            default: group = 9; break;
        }
        const u32 width = (sz == 1) ? 0u : (sz == 2) ? 1u : 2u;
        uop_pc = SEQ_FPGEN_RD[group][width];
        break;
    }

    case UOP_FPGEN_JOIN:
        uop_pc = SEQ_FPGEN_EXEC;
        break;

    case UOP_FPGEN_EXEC:
        fpgen_do_exec();
        prefetch_stage_program_fetch();
        break;

    case UOP_FPGEN_CTRL_EXEC:
        fpgen_control_read_done(u.a);
        break;

    case UOP_FPGEN_EA_ZX16:
        state.op[0].addr &= 0xFFFF;
        break;

    case UOP_FPGEN_RD_SETUP: {
        const u32 addr = state.op[0].addr + u.a;
        state.bus_cycle.addr = addr & cpu_traits<cpukind>::address_mask;
        pins.FC = MAKE_FC(u.b ? 1 : 0);
        pins.RW = 0;
        pins.Addr = addr & cpu_traits<cpukind>::address_mask;
        pins.UDS = pins.LDS = 1;
        break;
    }

    // 68040 MOVE16: addresses are line-aligned, so no odd-address fault checks apply.