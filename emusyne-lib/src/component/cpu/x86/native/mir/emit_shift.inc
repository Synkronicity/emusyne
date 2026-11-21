
    // C0/C1/D0/D1: grp2 masks the count to 31 on this family.
    static void shift_const(ectx &e, u32 sop, u32 bits, u32 count) {
        if (sop == SH_setmo) sop = SH_shl; // isa286+ alias
        const x86_mir_layout *L = e.L;
        const i64 mask = bits == 32 ? 0xFFFFFFFFll : (1ll << bits) - 1;
        if (bits == 32) e.e2(MIR_UEXT32, e.r(e.t1), e.r(e.oa));
        else e.e2(MIR_MOV, e.r(e.t1), e.r(e.oa));
        const auto finish_value = [&] {
            if (bits == 32) e.e2(MIR_EXT32, e.r(e.ores), e.r(e.t2));
            else e.e2(MIR_MOV, e.r(e.ores), e.r(e.t2));
        };
        const auto res_bit = [&](u32 bit, MIR_reg_t dst) {
            e.e3(MIR_URSH, e.r(dst), e.r(e.t2), e.i(bit));
            e.e3(MIR_AND, e.r(dst), e.r(dst), e.i(1));
        };
        switch (sop) {
            case SH_rol: {
                const u32 c = count % bits;
                if (c) {
                    e.e3(MIR_LSH, e.r(e.t2), e.r(e.t1), e.i(c));
                    e.e3(MIR_URSH, e.r(e.t3), e.r(e.t1), e.i(bits - c));
                    e.e3(MIR_OR, e.r(e.t2), e.r(e.t2), e.r(e.t3));
                    e.e3(MIR_AND, e.r(e.t2), e.r(e.t2), e.i(mask));
                } else {
                    e.e2(MIR_MOV, e.r(e.t2), e.r(e.t1));
                }
                finish_value();
                e.e3(MIR_AND, e.r(e.t3), e.r(e.t2), e.i(1)); // CF = res & 1
                e.stf(L->f_cf, e.t3);
                res_bit(bits - 1, e.t4);
                e.e3(MIR_XOR, e.r(e.t4), e.r(e.t4), e.r(e.t3)); // OF = msb ^ CF
                e.stf(L->f_of, e.t4);
                return;
            }
            case SH_ror: {
                const u32 c = count % bits;
                if (c) {
                    e.e3(MIR_URSH, e.r(e.t2), e.r(e.t1), e.i(c));
                    e.e3(MIR_LSH, e.r(e.t3), e.r(e.t1), e.i(bits - c));
                    e.e3(MIR_OR, e.r(e.t2), e.r(e.t2), e.r(e.t3));
                    e.e3(MIR_AND, e.r(e.t2), e.r(e.t2), e.i(mask));
                } else {
                    e.e2(MIR_MOV, e.r(e.t2), e.r(e.t1));
                }
                finish_value();
                res_bit(bits - 1, e.t3); // CF = msb
                e.stf(L->f_cf, e.t3);
                res_bit(bits - 2, e.t4); // OF = msb ^ msb-1
                e.e3(MIR_XOR, e.r(e.t4), e.r(e.t4), e.r(e.t3));
                e.stf(L->f_of, e.t4);
                return;
            }
            case SH_rcl: {
                const u32 c = count % (bits + 1); // (bits+1)-wide rotate through CF
                if (c == 0) { // full revolutions: value and CF unchanged, OF recomputed
                    e.e2(MIR_MOV, e.r(e.t2), e.r(e.t1));
                    finish_value();
                    e.ldf(L->f_cf, e.t3);
                } else {
                    e.ldf(L->f_cf, e.t0);
                    e.e3(MIR_LSH, e.r(e.t2), e.r(e.t1), e.i(c));
                    e.e3(MIR_LSH, e.r(e.t3), e.r(e.t0), e.i(c - 1));
                    e.e3(MIR_OR, e.r(e.t2), e.r(e.t2), e.r(e.t3));
                    e.e3(MIR_URSH, e.r(e.t3), e.r(e.t1), e.i(bits + 1 - c));
                    e.e3(MIR_OR, e.r(e.t2), e.r(e.t2), e.r(e.t3));
                    e.e3(MIR_AND, e.r(e.t2), e.r(e.t2), e.i(mask));
                    finish_value();
                    e.e3(MIR_URSH, e.r(e.t3), e.r(e.t1), e.i(bits - c)); // CF = old bit (bits-c)
                    e.e3(MIR_AND, e.r(e.t3), e.r(e.t3), e.i(1));
                    e.stf(L->f_cf, e.t3);
                }
                res_bit(bits - 1, e.t4);
                e.e3(MIR_XOR, e.r(e.t4), e.r(e.t4), e.r(e.t3)); // OF = msb ^ CF
                e.stf(L->f_of, e.t4);
                return;
            }
            case SH_rcr: {
                const u32 c = count % (bits + 1);
                if (c == 0) {
                    e.e2(MIR_MOV, e.r(e.t2), e.r(e.t1));
                    finish_value();
                } else {
                    e.ldf(L->f_cf, e.t0);
                    e.e3(MIR_URSH, e.r(e.t2), e.r(e.t1), e.i(c));
                    e.e3(MIR_LSH, e.r(e.t3), e.r(e.t0), e.i(bits - c));
                    e.e3(MIR_OR, e.r(e.t2), e.r(e.t2), e.r(e.t3));
                    e.e3(MIR_LSH, e.r(e.t3), e.r(e.t1), e.i(bits + 1 - c));
                    e.e3(MIR_OR, e.r(e.t2), e.r(e.t2), e.r(e.t3));
                    e.e3(MIR_AND, e.r(e.t2), e.r(e.t2), e.i(mask));
                    finish_value();
                    e.e3(MIR_URSH, e.r(e.t3), e.r(e.t1), e.i(c - 1)); // CF = old bit (c-1)
                    e.e3(MIR_AND, e.r(e.t3), e.r(e.t3), e.i(1));
                    e.stf(L->f_cf, e.t3);
                }
                res_bit(bits - 1, e.t3); // OF = msb ^ msb-1 (post)
                res_bit(bits - 2, e.t4);
                e.e3(MIR_XOR, e.r(e.t4), e.r(e.t4), e.r(e.t3));
                e.stf(L->f_of, e.t4);
                return;
            }
            case SH_shl: {
                if (count < bits) {
                    e.e3(MIR_LSH, e.r(e.t2), e.r(e.t1), e.i(count));
                    e.e3(MIR_AND, e.r(e.t2), e.r(e.t2), e.i(mask));
                    e.e3(MIR_URSH, e.r(e.t3), e.r(e.t1), e.i(bits - count)); // CF = bit (bits-count)
                    e.e3(MIR_AND, e.r(e.t3), e.r(e.t3), e.i(1));
                } else if (count == bits) {
                    e.e2(MIR_MOV, e.r(e.t2), e.i(0));
                    e.e3(MIR_AND, e.r(e.t3), e.r(e.t1), e.i(1)); // last bit out is bit 0
                } else { // narrow count exceeds the operand width
                    e.e2(MIR_MOV, e.r(e.t2), e.i(0));
                    if (C::traits::byte_shift_carry_recirc &&
                        bits == 8 && (count & 7) == 0) {
                        e.e3(MIR_AND, e.r(e.t3), e.r(e.t1), e.i(1));
                    } else {
                        e.e2(MIR_MOV, e.r(e.t3), e.i(0));
                    }
                }
                finish_value();
                e.stf(L->f_cf, e.t3);
                if (C::traits::byte_shift_carry_recirc &&
                    bits == 8 && count > 8) { // 386 barrel: OF mirrors CF
                    e.stf(L->f_of, e.t3);
                } else {
                    res_bit(bits - 1, e.t4);
                    e.e3(MIR_XOR, e.r(e.t4), e.r(e.t4), e.r(e.t3));
                    e.stf(L->f_of, e.t4);
                }
                e.stf_imm(L->f_af, 1);
                e.szp(e.ores, bits);
                return;
            }
            case SH_shr: {
                if (count < bits) {
                    e.e3(MIR_URSH, e.r(e.t2), e.r(e.t1), e.i(count));
                    e.e3(MIR_URSH, e.r(e.t3), e.r(e.t1), e.i(count - 1)); // CF = bit (count-1)
                    e.e3(MIR_AND, e.r(e.t3), e.r(e.t3), e.i(1));
                } else if (count == bits) {
                    e.e2(MIR_MOV, e.r(e.t2), e.i(0));
                    e.e3(MIR_URSH, e.r(e.t3), e.r(e.t1), e.i(bits - 1));
                    e.e3(MIR_AND, e.r(e.t3), e.r(e.t3), e.i(1));
                } else {
                    e.e2(MIR_MOV, e.r(e.t2), e.i(0));
                    if (C::traits::byte_shift_carry_recirc &&
                        bits == 8 && (count & 7) == 0) {
                        e.e3(MIR_URSH, e.r(e.t3), e.r(e.t1), e.i(7));
                        e.e3(MIR_AND, e.r(e.t3), e.r(e.t3), e.i(1));
                    } else {
                        e.e2(MIR_MOV, e.r(e.t3), e.i(0));
                    }
                }
                finish_value();
                e.stf(L->f_cf, e.t3);
                if (count == 1) { // OF = original msb; 0 for every longer count
                    e.e3(MIR_URSH, e.r(e.t4), e.r(e.t1), e.i(bits - 1));
                    e.e3(MIR_AND, e.r(e.t4), e.r(e.t4), e.i(1));
                    e.stf(L->f_of, e.t4);
                } else {
                    e.stf_imm(L->f_of, 0);
                }
                e.stf_imm(L->f_af, 1);
                e.szp(e.ores, bits);
                return;
            }
            default: { // SH_sar
                MIR_reg_t sv = e.t0;
                e.e2(bits == 32 ? MIR_EXT32 : bits == 16 ? MIR_EXT16 : MIR_EXT8, e.r(sv),
                     e.r(e.t1));
                e.e3(MIR_RSH, e.r(e.t3), e.r(sv), e.i(count - 1)); // CF = bit (count-1), sign-filled
                e.e3(MIR_AND, e.r(e.t3), e.r(e.t3), e.i(1));
                e.stf(L->f_cf, e.t3);
                e.e3(MIR_RSH, e.r(e.t2), e.r(sv), e.i(count));
                e.e3(MIR_AND, e.r(e.t2), e.r(e.t2), e.i(mask));
                finish_value();
                e.stf_imm(L->f_of, 0);
                e.stf_imm(L->f_af, 1);
                e.szp(e.ores, bits);
                return;
            }
        }
    }

    static void shift32_cl(ectx &e, u32 sop) {
        if (sop == SH_setmo) sop = SH_shl;
        const x86_mir_layout *L = e.L;
        e.e2(MIR_UEXT32, e.r(e.t1), e.r(e.oa));
        switch (sop) {
            case SH_rol: {
                e.e3(MIR_LSH, e.r(e.t2), e.r(e.t1), e.r(e.tcnt));
                e.e2(MIR_MOV, e.r(e.t3), e.i(32));
                e.e3(MIR_SUB, e.r(e.t3), e.r(e.t3), e.r(e.tcnt));
                e.e3(MIR_URSH, e.r(e.t3), e.r(e.t1), e.r(e.t3));
                e.e3(MIR_OR, e.r(e.t2), e.r(e.t2), e.r(e.t3));
                e.e2(MIR_EXT32, e.r(e.ores), e.r(e.t2));
                e.e3(MIR_AND, e.r(e.t3), e.r(e.t2), e.i(1)); // CF = res & 1
                e.stf(L->f_cf, e.t3);
                e.e3(MIR_URSHS, e.r(e.t4), e.r(e.ores), e.i(31));
                e.e3(MIR_XOR, e.r(e.t4), e.r(e.t4), e.r(e.t3));
                e.stf(L->f_of, e.t4);
                return;
            }
            case SH_ror: {
                e.e3(MIR_URSH, e.r(e.t2), e.r(e.t1), e.r(e.tcnt));
                e.e2(MIR_MOV, e.r(e.t3), e.i(32));
                e.e3(MIR_SUB, e.r(e.t3), e.r(e.t3), e.r(e.tcnt));
                e.e3(MIR_LSH, e.r(e.t3), e.r(e.t1), e.r(e.t3));
                e.e3(MIR_OR, e.r(e.t2), e.r(e.t2), e.r(e.t3));
                e.e2(MIR_EXT32, e.r(e.ores), e.r(e.t2));
                e.e3(MIR_URSHS, e.r(e.t3), e.r(e.ores), e.i(31)); // CF = msb
                e.stf(L->f_cf, e.t3);
                e.e2(MIR_UEXT32, e.r(e.t4), e.r(e.ores));
                e.e3(MIR_URSH, e.r(e.t4), e.r(e.t4), e.i(30));
                e.e3(MIR_AND, e.r(e.t4), e.r(e.t4), e.i(1));
                e.e3(MIR_XOR, e.r(e.t4), e.r(e.t4), e.r(e.t3));
                e.stf(L->f_of, e.t4);
                return;
            }
            case SH_rcl: case SH_rcr: {
                // Rotate-through-carry by CL: count masked to 0x1F; only CF/OF change.
                const bool left = (sop == SH_rcl);
                e.e2(MIR_MOV, e.r(e.t1), e.r(e.oa));
                e.e3(MIR_AND, e.r(e.t1), e.r(e.t1), e.i(0xFFFFFFFFll));
                e.ldf(L->f_cf, e.t3);
                e.e2(MIR_MOV, e.r(e.t4), e.i(0));
                MIR_label_t Lloop = e.lab(), Ldone = e.lab();
                e.place(Lloop);
                e.br(MIR_UBGE, Ldone, e.r(e.t4), e.r(e.tcnt));
                if (left) {
                    e.e3(MIR_URSH, e.r(e.t5), e.r(e.t1), e.i(31));
                    e.e3(MIR_AND, e.r(e.t5), e.r(e.t5), e.i(1));
                    e.e3(MIR_LSH, e.r(e.t1), e.r(e.t1), e.i(1));
                    e.e3(MIR_OR, e.r(e.t1), e.r(e.t1), e.r(e.t3));
                    e.e3(MIR_AND, e.r(e.t1), e.r(e.t1), e.i(0xFFFFFFFFll));
                } else {
                    e.e3(MIR_AND, e.r(e.t5), e.r(e.t1), e.i(1));
                    e.e3(MIR_URSH, e.r(e.t1), e.r(e.t1), e.i(1));
                    e.e3(MIR_LSH, e.r(e.t2), e.r(e.t3), e.i(31));
                    e.e3(MIR_OR, e.r(e.t1), e.r(e.t1), e.r(e.t2));
                }
                e.e2(MIR_MOV, e.r(e.t3), e.r(e.t5));
                e.e3(MIR_ADD, e.r(e.t4), e.r(e.t4), e.i(1));
                e.jmp(Lloop);
                e.place(Ldone);
                e.e2(MIR_EXT32, e.r(e.ores), e.r(e.t1));
                e.stf(L->f_cf, e.t3);
                e.e3(MIR_URSH, e.r(e.t5), e.r(e.t1), e.i(31)); // OF = msb ^ (rcl:CF / rcr:msb-1)
                if (left) {
                    e.e3(MIR_XOR, e.r(e.t5), e.r(e.t5), e.r(e.t3));
                } else {
                    e.e3(MIR_URSH, e.r(e.t2), e.r(e.t1), e.i(30));
                    e.e3(MIR_XOR, e.r(e.t5), e.r(e.t5), e.r(e.t2));
                }
                e.e3(MIR_AND, e.r(e.t5), e.r(e.t5), e.i(1));
                e.stf(L->f_of, e.t5);
                return;
            }
            case SH_shl: {
                e.e2(MIR_MOV, e.r(e.t3), e.i(32));
                e.e3(MIR_SUB, e.r(e.t3), e.r(e.t3), e.r(e.tcnt));
                e.e3(MIR_URSH, e.r(e.t3), e.r(e.t1), e.r(e.t3)); // CF = bit (32-count)
                e.e3(MIR_AND, e.r(e.t3), e.r(e.t3), e.i(1));
                e.stf(L->f_cf, e.t3);
                e.e3(MIR_LSHS, e.r(e.ores), e.r(e.oa), e.r(e.tcnt));
                e.e3(MIR_URSHS, e.r(e.t4), e.r(e.ores), e.i(31));
                e.e3(MIR_XOR, e.r(e.t4), e.r(e.t4), e.r(e.t3));
                e.stf(L->f_of, e.t4);
                e.stf_imm(L->f_af, 1);
                e.szp(e.ores, 32);
                return;
            }
            case SH_shr: {
                e.e3(MIR_SUB, e.r(e.t3), e.r(e.tcnt), e.i(1));
                e.e3(MIR_URSH, e.r(e.t3), e.r(e.t1), e.r(e.t3)); // CF = bit (count-1)
                e.e3(MIR_AND, e.r(e.t3), e.r(e.t3), e.i(1));
                e.stf(L->f_cf, e.t3);
                e.e3(MIR_URSH, e.r(e.t2), e.r(e.t1), e.r(e.tcnt));
                e.e2(MIR_EXT32, e.r(e.ores), e.r(e.t2));
                e.e3(MIR_EQ, e.r(e.t4), e.r(e.tcnt), e.i(1)); // OF = (count==1) & original msb
                e.e3(MIR_URSH, e.r(e.t2), e.r(e.t1), e.i(31));
                e.e3(MIR_AND, e.r(e.t4), e.r(e.t4), e.r(e.t2));
                e.stf(L->f_of, e.t4);
                e.stf_imm(L->f_af, 1);
                e.szp(e.ores, 32);
                return;
            }
            default: { // SH_sar
                e.e3(MIR_SUB, e.r(e.t3), e.r(e.tcnt), e.i(1));
                e.e3(MIR_RSHS, e.r(e.t3), e.r(e.oa), e.r(e.t3)); // CF = bit (count-1), arithmetic
                e.e3(MIR_AND, e.r(e.t3), e.r(e.t3), e.i(1));
                e.stf(L->f_cf, e.t3);
                e.e3(MIR_RSHS, e.r(e.ores), e.r(e.oa), e.r(e.tcnt));
                e.stf_imm(L->f_of, 0);
                e.stf_imm(L->f_af, 1);
                e.szp(e.ores, 32);
                return;
            }
        }
    }

    template<u32 Bits>
    static void shift_narrow_cl(ectx &e, u32 sop) {
        static_assert(Bits == 8 || Bits == 16);
        if (sop == SH_setmo) sop = SH_shl;
        const x86_mir_layout *L = e.L;
        e.e3(MIR_AND, e.r(e.t1), e.r(e.oa), e.i((1u << Bits) - 1));
        e.e2(MIR_MOV, e.r(e.t4), e.i(0)); // i
        MIR_label_t Lloop = e.lab(), Ldone = e.lab();
        const auto begin_step = [&] {
            e.place(Lloop);
            e.br(MIR_UBGE, Ldone, e.r(e.t4), e.r(e.tcnt));
        };
        const auto finish_steps = [&] {
            e.e3(MIR_ADD, e.r(e.t4), e.r(e.t4), e.i(1));
            e.jmp(Lloop);
            e.place(Ldone);
        };
        switch (sop) {
            case SH_rol:
                begin_step();
                e.e3(MIR_LSH, e.r(e.t2), e.r(e.t1), e.i(1));
                e.e3(MIR_URSH, e.r(e.t3), e.r(e.t1), e.i(Bits - 1));
                e.e3(MIR_OR, e.r(e.t1), e.r(e.t2), e.r(e.t3));
                e.e3(MIR_AND, e.r(e.t1), e.r(e.t1), e.i((1u << Bits) - 1));
                finish_steps();
                e.e2(MIR_MOV, e.r(e.ores), e.r(e.t1));
                e.e3(MIR_AND, e.r(e.t3), e.r(e.t1), e.i(1)); // CF = res&1
                e.stf(L->f_cf, e.t3);
                e.e3(MIR_URSH, e.r(e.t5), e.r(e.t1), e.i(Bits - 1));
                e.e3(MIR_XOR, e.r(e.t5), e.r(e.t5), e.r(e.t3)); // OF = msb ^ CF
                e.e3(MIR_AND, e.r(e.t5), e.r(e.t5), e.i(1));
                e.stf(L->f_of, e.t5);
                return;
            case SH_ror:
                begin_step();
                e.e3(MIR_URSH, e.r(e.t2), e.r(e.t1), e.i(1));
                e.e3(MIR_LSH, e.r(e.t3), e.r(e.t1), e.i(Bits - 1));
                e.e3(MIR_OR, e.r(e.t1), e.r(e.t2), e.r(e.t3));
                e.e3(MIR_AND, e.r(e.t1), e.r(e.t1), e.i((1u << Bits) - 1));
                finish_steps();
                e.e2(MIR_MOV, e.r(e.ores), e.r(e.t1));
                e.e3(MIR_URSH, e.r(e.t3), e.r(e.t1), e.i(Bits - 1)); // CF = MSB
                e.e3(MIR_AND, e.r(e.t3), e.r(e.t3), e.i(1));
                e.stf(L->f_cf, e.t3);
                e.e3(MIR_URSH, e.r(e.t5), e.r(e.t1), e.i(Bits - 2)); // OF = MSB ^ next bit
                e.e3(MIR_AND, e.r(e.t5), e.r(e.t5), e.i(1));
                e.e3(MIR_XOR, e.r(e.t5), e.r(e.t5), e.r(e.t3));
                e.stf(L->f_of, e.t5);
                return;
            case SH_rcl:
                e.ldf(L->f_cf, e.t3);
                begin_step();
                e.e3(MIR_URSH, e.r(e.t5), e.r(e.t1), e.i(Bits - 1));
                e.e3(MIR_AND, e.r(e.t5), e.r(e.t5), e.i(1));
                e.e3(MIR_LSH, e.r(e.t1), e.r(e.t1), e.i(1));
                e.e3(MIR_OR, e.r(e.t1), e.r(e.t1), e.r(e.t3));
                e.e3(MIR_AND, e.r(e.t1), e.r(e.t1), e.i((1u << Bits) - 1));
                e.e2(MIR_MOV, e.r(e.t3), e.r(e.t5));
                finish_steps();
                e.e2(MIR_MOV, e.r(e.ores), e.r(e.t1));
                e.stf(L->f_cf, e.t3);
                e.e3(MIR_URSH, e.r(e.t5), e.r(e.t1), e.i(Bits - 1)); // OF = msb ^ CF
                e.e3(MIR_XOR, e.r(e.t5), e.r(e.t5), e.r(e.t3));
                e.e3(MIR_AND, e.r(e.t5), e.r(e.t5), e.i(1));
                e.stf(L->f_of, e.t5);
                return;
            case SH_rcr:
                e.ldf(L->f_cf, e.t3);
                begin_step();
                e.e3(MIR_AND, e.r(e.t5), e.r(e.t1), e.i(1));
                e.e3(MIR_URSH, e.r(e.t1), e.r(e.t1), e.i(1));
                e.e3(MIR_LSH, e.r(e.t2), e.r(e.t3), e.i(Bits - 1));
                e.e3(MIR_OR, e.r(e.t1), e.r(e.t1), e.r(e.t2));
                e.e2(MIR_MOV, e.r(e.t3), e.r(e.t5));
                finish_steps();
                e.e2(MIR_MOV, e.r(e.ores), e.r(e.t1));
                e.stf(L->f_cf, e.t3);
                e.e3(MIR_URSH, e.r(e.t5), e.r(e.t1), e.i(Bits - 1)); // OF = MSB ^ next bit
                e.e3(MIR_URSH, e.r(e.t2), e.r(e.t1), e.i(Bits - 2));
                e.e3(MIR_XOR, e.r(e.t5), e.r(e.t5), e.r(e.t2));
                e.e3(MIR_AND, e.r(e.t5), e.r(e.t5), e.i(1));
                e.stf(L->f_of, e.t5);
                return;
            case SH_shl:
                begin_step();
                e.e3(MIR_URSH, e.r(e.t3), e.r(e.t1), e.i(Bits - 1));
                e.e3(MIR_AND, e.r(e.t3), e.r(e.t3), e.i(1));
                e.e3(MIR_LSH, e.r(e.t1), e.r(e.t1), e.i(1));
                e.e3(MIR_AND, e.r(e.t1), e.r(e.t1), e.i((1u << Bits) - 1));
                e.e3(MIR_URSH, e.r(e.t5), e.r(e.t1), e.i(Bits - 1));
                e.e3(MIR_XOR, e.r(e.t5), e.r(e.t5), e.r(e.t3));
                e.e3(MIR_AND, e.r(e.t5), e.r(e.t5), e.i(1));
                finish_steps();
                if constexpr (Bits == 8 && C::traits::byte_shift_carry_recirc)
                    emit_byte_shift_recirc(e, true);
                e.e2(MIR_MOV, e.r(e.ores), e.r(e.t1));
                e.stf(L->f_cf, e.t3);
                e.stf(L->f_of, e.t5);
                e.stf_imm(L->f_af, 1);
                e.szp(e.t1, Bits);
                return;
            case SH_shr:
                begin_step();
                e.e3(MIR_AND, e.r(e.t3), e.r(e.t1), e.i(1));
                e.e3(MIR_URSH, e.r(e.t5), e.r(e.t1), e.i(Bits - 1));
                e.e3(MIR_AND, e.r(e.t5), e.r(e.t5), e.i(1));
                e.e3(MIR_URSH, e.r(e.t1), e.r(e.t1), e.i(1));
                finish_steps();
                if constexpr (Bits == 8 && C::traits::byte_shift_carry_recirc)
                    emit_byte_shift_recirc(e, false);
                e.e2(MIR_MOV, e.r(e.ores), e.r(e.t1));
                e.stf(L->f_cf, e.t3);
                e.stf(L->f_of, e.t5);
                e.stf_imm(L->f_af, 1);
                e.szp(e.t1, Bits);
                return;
            default: // SH_sar
                begin_step();
                e.e3(MIR_AND, e.r(e.t3), e.r(e.t1), e.i(1));
                e.e3(MIR_URSH, e.r(e.t2), e.r(e.t1), e.i(1));
                e.e3(MIR_AND, e.r(e.t5), e.r(e.t1), e.i(1u << (Bits - 1)));
                e.e3(MIR_OR, e.r(e.t1), e.r(e.t2), e.r(e.t5));
                finish_steps();
                e.e2(MIR_MOV, e.r(e.ores), e.r(e.t1));
                e.stf(L->f_cf, e.t3);
                e.stf_imm(L->f_of, 0);
                e.stf_imm(L->f_af, 1);
                e.szp(e.t1, Bits);
                return;
        }
    }

    // 386 byte-lane recirculation for SHL/SHR by CL with count>8: CF = (count&7)==0 ? end-bit : 0,
    // end-bit = oa&1 (SHL) or (oa>>7)&1 (SHR). SHL also sets OF=CF; SHR leaves OF.
    static void emit_byte_shift_recirc(ectx &e, bool shl) {
        MIR_label_t Lno = e.lab();
        e.br(MIR_UBLE, Lno, e.r(e.tcnt), e.i(8));
        e.e3(MIR_AND, e.r(e.t2), e.r(e.tcnt), e.i(7));
        MIR_label_t Lzero = e.lab(), Lovr = e.lab();
        e.br(MIR_BNE, Lzero, e.r(e.t2), e.i(0)); // (count&7)!=0 -> CF=0
        if (shl) e.e3(MIR_AND, e.r(e.t3), e.r(e.oa), e.i(1)); // CF = oa & 1
        else { e.e3(MIR_URSH, e.r(e.t3), e.r(e.oa), e.i(7)); e.e3(MIR_AND, e.r(e.t3), e.r(e.t3), e.i(1)); }
        e.jmp(Lovr);
        e.place(Lzero);
        e.e2(MIR_MOV, e.r(e.t3), e.i(0));
        e.place(Lovr);
        if (shl) e.e2(MIR_MOV, e.r(e.t5), e.r(e.t3)); // SHL: OF = CF
        e.place(Lno);
    }
