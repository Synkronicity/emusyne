// 00-05 / 08-0D / 10-15 / 18-1D / 20-25 / 28-2D / 30-35 / 38-3D
template<variants V>
u32 core<V>::checked_near_branch_target(core *cpu, u32 target) {
    if (!cpu->d.osize32) target = static_cast<u16>(target);
    if constexpr (traits::isa386)
        if (target > cpu->segd[SEG_CS].limit) cpu->fault(13);
    return target;
}

template<variants V>
void core<V>::ins_alu_rm_r(core *cpu) {
    [[clang::always_inline]] ins_alu_rm_r_impl<-1, rm_form::dynamic, -1>(cpu);
}

template<variants V>
template<i32 FixedOpcode, typename core<V>::rm_form Form, i32 FixedOsize, bool GuardedMemory>
void core<V>::ins_alu_rm_r_impl(core *cpu) {
    const u32 opcode = FixedOpcode >= 0 ? static_cast<u32>(FixedOpcode) : cpu->d.opcode;
    const u32 aop = (opcode >> 3) & 7;
    const u32 form = opcode & 7;
    const bool osize32 = FixedOsize >= 0 ? FixedOsize != 0 : cpu->d.osize32;
    switch (form) {
        case 0: { // r/m8, r8
            cpu->template prepare_modrm<Form>();
            const u8 source = *cpu->reg8[(cpu->d.modrm >> 3) & 7];
            if constexpr (Form == rm_form::memory) {
                if (aop == ALU_cmp) {
                    cpu->alu8(aop, cpu->template cached_read<u8, GuardedMemory>(cpu->d.ea_seg, cpu->d.ea_off), source);
                } else {
                    auto destination = cpu->template resolve_rmw<u8, GuardedMemory>(cpu->d.ea_seg, cpu->d.ea_off);
                    const auto result = cpu->template calculate_alu<u8>(aop, destination.value, source);
                    cpu->commit_rmw(destination, result.value);
                    cpu->commit_alu(result, aop);
                }
            } else if constexpr (Form == rm_form::dynamic) {
                if (!cpu->d.ea_is_reg) {
                    if (aop == ALU_cmp) {
                        cpu->alu8(aop, cpu->template cached_read<u8>(cpu->d.ea_seg, cpu->d.ea_off), source);
                    } else {
                        auto destination = cpu->template resolve_rmw<u8>(cpu->d.ea_seg, cpu->d.ea_off);
                        const auto result = cpu->template calculate_alu<u8>(aop, destination.value, source);
                        cpu->commit_rmw(destination, result.value);
                        cpu->commit_alu(result, aop);
                    }
                } else {
                    const u8 result = cpu->alu8(aop, cpu->template read_rm_form<u8, Form>(), source);
                    if (aop != ALU_cmp) cpu->template write_rm_form<u8, Form>(result);
                }
            } else {
                const u8 result = cpu->alu8(aop, cpu->template read_rm_form<u8, Form>(), source);
                if (aop != ALU_cmp) cpu->template write_rm_form<u8, Form>(result);
            }
            if constexpr (Form == rm_form::dynamic)
                cpu->d.cyc += cpu->d.ea_is_reg ? cyc(3, 1) : cyc(16, 3);
            else
                cpu->d.cyc += Form == rm_form::reg ? cyc(3, 1) : cyc(16, 3);
            break;
        }
        case 1: { // r/m16|32, r16|32
            cpu->template prepare_modrm<Form>();
            if (osize32) {
                const u32 source = *cpu->reg32[(cpu->d.modrm >> 3) & 7];
                if constexpr (Form == rm_form::memory) {
                    if (aop == ALU_cmp) {
                        cpu->alu32(aop, cpu->template cached_read<u32, GuardedMemory>(cpu->d.ea_seg, cpu->d.ea_off), source);
                    } else {
                        auto destination = cpu->template resolve_rmw<u32, GuardedMemory>(cpu->d.ea_seg, cpu->d.ea_off);
                        const auto result = cpu->template calculate_alu<u32>(aop, destination.value, source);
                        cpu->commit_rmw(destination, result.value);
                        cpu->commit_alu(result, aop);
                    }
                } else if constexpr (Form == rm_form::dynamic) {
                    if (!cpu->d.ea_is_reg) {
                        if (aop == ALU_cmp) {
                            cpu->alu32(aop, cpu->template cached_read<u32>(cpu->d.ea_seg, cpu->d.ea_off), source);
                        } else {
                            auto destination = cpu->template resolve_rmw<u32>(cpu->d.ea_seg, cpu->d.ea_off);
                            const auto result = cpu->template calculate_alu<u32>(aop, destination.value, source);
                            cpu->commit_rmw(destination, result.value);
                            cpu->commit_alu(result, aop);
                        }
                    } else {
                        const u32 result = cpu->alu32(aop, cpu->template read_rm_form<u32, Form>(), source);
                        if (aop != ALU_cmp) cpu->template write_rm_form<u32, Form>(result);
                    }
                } else {
                    const u32 result = cpu->alu32(aop, cpu->template read_rm_form<u32, Form>(), source);
                    if (aop != ALU_cmp) cpu->template write_rm_form<u32, Form>(result);
                }
            } else {
                const u16 source = *cpu->reg16[(cpu->d.modrm >> 3) & 7];
                if constexpr (Form == rm_form::memory) {
                    if (aop == ALU_cmp) {
                        cpu->alu16(aop, cpu->template cached_read<u16, GuardedMemory>(cpu->d.ea_seg, cpu->d.ea_off), source);
                    } else {
                        auto destination = cpu->template resolve_rmw<u16, GuardedMemory>(cpu->d.ea_seg, cpu->d.ea_off);
                        const auto result = cpu->template calculate_alu<u16>(aop, destination.value, source);
                        cpu->commit_rmw(destination, result.value);
                        cpu->commit_alu(result, aop);
                    }
                } else if constexpr (Form == rm_form::dynamic) {
                    if (!cpu->d.ea_is_reg) {
                        if (aop == ALU_cmp) {
                            cpu->alu16(aop, cpu->template cached_read<u16>(cpu->d.ea_seg, cpu->d.ea_off), source);
                        } else {
                            auto destination = cpu->template resolve_rmw<u16>(cpu->d.ea_seg, cpu->d.ea_off);
                            const auto result = cpu->template calculate_alu<u16>(aop, destination.value, source);
                            cpu->commit_rmw(destination, result.value);
                            cpu->commit_alu(result, aop);
                        }
                    } else {
                        const u16 result = cpu->alu16(aop, cpu->template read_rm_form<u16, Form>(), source);
                        if (aop != ALU_cmp) cpu->template write_rm_form<u16, Form>(result);
                    }
                } else {
                    const u16 result = cpu->alu16(aop, cpu->template read_rm_form<u16, Form>(), source);
                    if (aop != ALU_cmp) cpu->template write_rm_form<u16, Form>(result);
                }
            }
            if constexpr (Form == rm_form::dynamic)
                cpu->d.cyc += cpu->d.ea_is_reg ? cyc(3, 1) : cyc(16, 3);
            else
                cpu->d.cyc += Form == rm_form::reg ? cyc(3, 1) : cyc(16, 3);
            break;
        }
        case 2: { // r8, r/m8
            cpu->template prepare_modrm<Form>();
            u8 *dst = cpu->reg8[(cpu->d.modrm >> 3) & 7];
            u8 res = cpu->alu8(aop, *dst, cpu->template read_rm_form<u8, Form, GuardedMemory>());
            if (aop != ALU_cmp) *dst = res;
            if constexpr (Form == rm_form::dynamic)
                cpu->d.cyc += cpu->d.ea_is_reg ? cyc(3, 1) : cyc(9, 2);
            else
                cpu->d.cyc += Form == rm_form::reg ? cyc(3, 1) : cyc(9, 2);
            break;
        }
        case 3: { // r16|32, r/m16|32
            cpu->template prepare_modrm<Form>();
            if (osize32) {
                u32 *dst = cpu->reg32[(cpu->d.modrm >> 3) & 7];
                u32 res = cpu->alu32(aop, *dst, cpu->template read_rm_form<u32, Form, GuardedMemory>());
                if (aop != ALU_cmp) *dst = res;
            } else {
                u16 *dst = cpu->reg16[(cpu->d.modrm >> 3) & 7];
                u16 res = cpu->alu16(aop, *dst, cpu->template read_rm_form<u16, Form, GuardedMemory>());
                if (aop != ALU_cmp) *dst = res;
            }
            if constexpr (Form == rm_form::dynamic)
                cpu->d.cyc += cpu->d.ea_is_reg ? cyc(3, 1) : cyc(9, 2);
            else
                cpu->d.cyc += Form == rm_form::reg ? cyc(3, 1) : cyc(9, 2);
            break;
        }
        case 4: { // AL, imm8
            u8 res = cpu->alu8(aop, cpu->regs.AL, cpu->immediate8());
            if (aop != ALU_cmp) cpu->regs.AL = res;
            cpu->d.cyc += cyc(4, 1);
            break;
        }
        case 5: { // AX|EAX, imm
            if (osize32) {
                u32 res = cpu->alu32(aop, cpu->regs.EAX, cpu->immediate32());
                if (aop != ALU_cmp) cpu->regs.EAX = res;
            } else {
                u16 res = cpu->alu16(aop, cpu->regs.AX, cpu->immediate16());
                if (aop != ALU_cmp) cpu->regs.AX = res;
            }
            cpu->d.cyc += cyc(4, 1);
            break;
        }
        default: break;
    }
}

// 06/07/0E/0F/16/17/1E/1F: PUSH/POP seg
template<variants V>
void core<V>::ins_alu_seg_pushpop(core *cpu) {
    [[clang::always_inline]] ins_alu_seg_pushpop_impl<-1>(cpu);
}

template<variants V>
template<i32 FixedOpcode>
void core<V>::ins_alu_seg_pushpop_impl(core *cpu) {
    const u32 opcode = FixedOpcode >= 0 ? static_cast<u32>(FixedOpcode) : cpu->d.opcode;
    const u32 sr = (opcode >> 3) & 3;
    if (opcode & 1) {
        u32 stack_esp = cpu->regs.ESP;
        const u16 selector = cpu->pop_seg(stack_esp);
        // Descriptor qualification, including its Accessed-bit write, can fault.
        cpu->set_seg(sr, selector, true); // o32 still reads only a word, but ESP steps by 4
        cpu->regs.ESP = stack_esp;
        if (sr == SEG_SS) cpu->interrupt_inhibit = true;
        cpu->d.cyc += 8;
    } else {
        cpu->push_seg(*cpu->sreg[sr]);
        cpu->d.cyc += 10;
    }
}

// 27 DAA / 2F DAS / 37 AAA / 3F AAS
// DAA/DAS are the exact 808x algorithms: the second-stage threshold is 0x9F when AF was set
// coming IN, else 0x99, and OF has hardware range matrices.
template<variants V>
void core<V>::ins_bcd_adjust(core *cpu) {
    [[clang::always_inline]] ins_bcd_adjust_impl<-1>(cpu);
}

template<variants V>
template<i32 FixedOpcode, bool DirectCell>
void core<V>::ins_bcd_adjust_impl(core *cpu) {
#if defined(PC_CI_RUNTIME_PROFILES)
    if (cpu->flag_profile) [[unlikely]] cpu->flag_profile->read(
        static_cast<u8>(FP_CF | FP_AF), flag_consumer::bcd);
#endif

    const u32 opcode = FixedOpcode >= 0 ? static_cast<u32>(FixedOpcode) : cpu->d.opcode;
    switch (opcode) {
        case 0x27: { // DAA (286: threshold always 0x99; OF = OR of the performed steps' signed overflows)
            if (traits::isa286) {
                u8 a = cpu->regs.AL;
                u8 old_cf = cpu->regs.F.CF;
                bool adj = (a & 0x0F) > 9 || cpu->regs.F.AF;
                bool of = false;
                u8 res = a;
                if (adj) {
                    u8 r = res + 6;
                    of |= ((res ^ r) & (6 ^ r) & 0x80) != 0;
                    res = r;
                    cpu->regs.F.AF = 1;
                } else cpu->regs.F.AF = 0;
                if (a > 0x99 || old_cf) {
                    u8 r = res + 0x60;
                    of |= ((res ^ r) & (0x60 ^ r) & 0x80) != 0;
                    res = r;
                    cpu->regs.F.CF = 1;
                } else cpu->regs.F.CF = 0;
                cpu->regs.AL = res;
                cpu->regs.F.OF = of;
                cpu->szp8(res);
                break;
            }
            u8 old_al = cpu->regs.AL;
            u8 old_cf = cpu->regs.F.CF;
            u8 al_check = cpu->regs.F.AF ? 0x9F : 0x99;
            if (old_cf) cpu->regs.F.OF = cpu->regs.AL >= 0x1A && cpu->regs.AL <= 0x7F;
            else cpu->regs.F.OF = cpu->regs.AL >= 0x7A && cpu->regs.AL <= 0x7F;
            if ((cpu->regs.AL & 0x0F) > 9 || cpu->regs.F.AF) {
                cpu->regs.AL += 6;
                cpu->regs.F.AF = 1;
            } else cpu->regs.F.AF = 0;
            if (old_al > al_check || old_cf) {
                cpu->regs.AL += 0x60;
                cpu->regs.F.CF = 1;
            } else cpu->regs.F.CF = 0;
            cpu->szp8(cpu->regs.AL);
            break;
        }
        case 0x2F: { // DAS (286: threshold always 0x99; OF from performed sub steps)
            if (traits::isa286) {
                u8 a = cpu->regs.AL;
                u8 old_cf = cpu->regs.F.CF;
                bool adj = (a & 0x0F) > 9 || cpu->regs.F.AF;
                bool of = false;
                bool cf_borrow = false;
                u8 res = a;
                if (adj) {
                    u8 r = res - 6;
                    of |= ((res ^ 6) & (res ^ r) & 0x80) != 0;
                    cf_borrow = res < 6;
                    res = r;
                    cpu->regs.F.AF = 1;
                } else cpu->regs.F.AF = 0;
                if (a > 0x99 || old_cf) {
                    u8 r = res - 0x60;
                    of |= ((res ^ 0x60) & (res ^ r) & 0x80) != 0;
                    res = r;
                    cpu->regs.F.CF = 1;
                } else cpu->regs.F.CF = cf_borrow;
                cpu->regs.AL = res;
                cpu->regs.F.OF = of;
                cpu->szp8(res);
                break;
            }
            u8 old_al = cpu->regs.AL;
            u8 old_af = cpu->regs.F.AF;
            u8 old_cf = cpu->regs.F.CF;
            u8 al_check = old_af ? 0x9F : 0x99;
            if (!old_af && !old_cf) cpu->regs.F.OF = cpu->regs.AL >= 0x9A && cpu->regs.AL <= 0xDF;
            else if (old_af && !old_cf)
                cpu->regs.F.OF = (cpu->regs.AL >= 0x80 && cpu->regs.AL <= 0x85) || (cpu->regs.AL >= 0xA0 && cpu->regs.AL <= 0xE5);
            else if (!old_af && old_cf) cpu->regs.F.OF = cpu->regs.AL >= 0x80 && cpu->regs.AL <= 0xDF;
            else cpu->regs.F.OF = cpu->regs.AL >= 0x80 && cpu->regs.AL <= 0xE5;
            if ((cpu->regs.AL & 0x0F) > 9 || cpu->regs.F.AF) {
                cpu->regs.AL -= 6;
                cpu->regs.F.AF = 1;
            } else cpu->regs.F.AF = 0;
            if (old_al > al_check || old_cf) {
                cpu->regs.AL -= 0x60;
                cpu->regs.F.CF = 1;
            } else cpu->regs.F.CF = 0;
            cpu->szp8(cpu->regs.AL);
            break;
        }
        case 0x37: // AAA. 808x: AL-only adjust, AH exactly +1. 286: 16-bit ripple + SZP from pre-mask AL
            if ((cpu->regs.AL & 0x0F) > 9 || cpu->regs.F.AF) {
                if (traits::isa286) {
                    u8 a0 = cpu->regs.AL;
                    cpu->regs.AX += 6;
                    cpu->regs.F.OF = ((a0 ^ cpu->regs.AL) & (6 ^ cpu->regs.AL) & 0x80) != 0;
                    cpu->szp8(cpu->regs.AL);
                } else cpu->regs.AL += 6;
                cpu->regs.AH += 1;
                cpu->regs.F.AF = 1;
                cpu->regs.F.CF = 1;
            } else {
                cpu->regs.F.AF = 0;
                cpu->regs.F.CF = 0;
                if (traits::isa286) cpu->szp8(cpu->regs.AL);
            }
            if (traits::isa286 && !cpu->regs.F.CF) cpu->regs.F.OF = 0; // no-adjust path clears OF
            cpu->regs.AL &= 0x0F;
            break;
        case 0x3F: // AAS. 808x: no borrow ripple, AH exactly -1. 286: 16-bit ripple + SZP from pre-mask AL
            if ((cpu->regs.AL & 0x0F) > 9 || cpu->regs.F.AF) {
                if (traits::isa286) {
                    u8 a0 = cpu->regs.AL;
                    cpu->regs.AX -= 6;
                    cpu->regs.F.OF = ((a0 ^ 6) & (a0 ^ cpu->regs.AL) & 0x80) != 0;
                    cpu->szp8(cpu->regs.AL);
                } else cpu->regs.AL -= 6;
                cpu->regs.AH -= 1;
                cpu->regs.F.AF = 1;
                cpu->regs.F.CF = 1;
            } else {
                cpu->regs.F.AF = 0;
                cpu->regs.F.CF = 0;
                if (traits::isa286) cpu->szp8(cpu->regs.AL);
            }
            if (traits::isa286 && !cpu->regs.F.CF) cpu->regs.F.OF = 0; // no-adjust path clears OF
            cpu->regs.AL &= 0x0F;
            break;
        default: break;
    }
#if defined(PC_CI_RUNTIME_PROFILES)
    if (cpu->flag_profile) [[unlikely]] cpu->flag_profile->write(FP_ALL, flag_producer::bcd);
#endif

    if constexpr (!DirectCell) cpu->d.cyc += 4;
}

// 40-4F
template<variants V>
void core<V>::ins_inc_dec_r16(core *cpu) {
    [[clang::always_inline]] ins_inc_dec_r16_impl<-1>(cpu);
}

template<variants V>
template<i32 FixedOpcode>
void core<V>::ins_inc_dec_r16_impl(core *cpu) {
    const u32 opcode = FixedOpcode >= 0 ? static_cast<u32>(FixedOpcode) : cpu->d.opcode;
    u8 cf = cpu->regs.F.CF;
    if (cpu->d.osize32) {
        u32 *r = cpu->reg32[opcode & 7];
        *r = cpu->alu32((opcode & 8) ? ALU_sub : ALU_add, *r, 1, 0);
    } else {
        u16 *r = cpu->reg16[opcode & 7];
        *r = cpu->alu16((opcode & 8) ? ALU_sub : ALU_add, *r, 1, 0);
    }
    cpu->regs.F.CF = cf;
#if defined(PC_CI_RUNTIME_PROFILES)
    if (cpu->flag_profile) [[unlikely]]
        cpu->flag_profile->write(static_cast<u8>(FP_ALL & ~FP_CF), flag_producer::inc_dec);
#endif

    cpu->d.cyc += cyc(3, 1);
}

// 50-57: 808x PUSH SP pushes the DECREMENTED value; 286+ pushes the original
template<variants V>
void core<V>::ins_push_r16(core *cpu) {
    [[clang::always_inline]] ins_push_r16_impl<-1, false>(cpu);
}

template<variants V>
template<i32 FixedOpcode, bool GuardedFlatHost, bool GuardedEdHost>
void core<V>::ins_push_r16_impl(core *cpu) {
    const u32 opcode = FixedOpcode >= 0 ? static_cast<u32>(FixedOpcode) : cpu->d.opcode;
    if (cpu->d.osize32) {
        cpu->template cached_push32<GuardedFlatHost, GuardedEdHost>(*cpu->reg32[opcode & 7]);
        cpu->d.cyc += cyc(11, 1);
        return;
    }
    if (traits::push_sp_original) {
        cpu->template cached_push16<GuardedFlatHost>(*cpu->reg16[opcode & 7]);
    } else {
        const u16 next_sp = cpu->regs.SP - 2;
        const u16 value = (opcode & 7) == 4 ? next_sp : *cpu->reg16[opcode & 7];
        cpu->wr16(SEG_SS, next_sp, value);
        cpu->regs.SP = next_sp;
    }
    cpu->d.cyc += cyc(11, 1);
}

// 58-5F
template<variants V>
void core<V>::ins_pop_r16(core *cpu) {
    [[clang::always_inline]] ins_pop_r16_impl<-1, false>(cpu);
}

template<variants V>
template<i32 FixedOpcode, bool GuardedFlatHost>
void core<V>::ins_pop_r16_impl(core *cpu) {
    const u32 opcode = FixedOpcode >= 0 ? static_cast<u32>(FixedOpcode) : cpu->d.opcode;
    if (cpu->d.osize32) *cpu->reg32[opcode & 7] = cpu->template cached_pop32<GuardedFlatHost>();
    else *cpu->reg16[opcode & 7] = cpu->template cached_pop16<GuardedFlatHost>();
    cpu->d.cyc += cyc(8, 1);
}

// 70-7F (and 60-6F aliases)
template<variants V>
void core<V>::ins_jcc(core *cpu) {
    [[clang::always_inline]] ins_jcc_impl<-1>(cpu);
}

template<variants V>
template<i32 FixedOpcode>
void core<V>::ins_jcc_impl(core *cpu) {
    const u32 opcode = FixedOpcode >= 0 ? static_cast<u32>(FixedOpcode) : cpu->d.opcode;
    i16 disp = static_cast<i16>(sign_extend<8>(cpu->immediate8()));
    bool cond;
    const u32 condition = (opcode >> 1) & 7;
#if defined(PC_CI_RUNTIME_PROFILES)
    if (cpu->flag_profile) [[unlikely]] {
        static constexpr u8 masks[] = {
            FP_OF, FP_CF, FP_ZF, static_cast<u8>(FP_CF | FP_ZF), FP_SF, FP_PF,
            static_cast<u8>(FP_SF | FP_OF), static_cast<u8>(FP_ZF | FP_SF | FP_OF),
        };
        static constexpr flag_consumer consumers[] = {
            flag_consumer::jcc_o, flag_consumer::jcc_b, flag_consumer::jcc_e,
            flag_consumer::jcc_be, flag_consumer::jcc_s, flag_consumer::jcc_p,
            flag_consumer::jcc_l, flag_consumer::jcc_le,
        };
        cpu->flag_profile->read(masks[condition], consumers[condition]);
    }
#endif

    switch (condition) {
        case 0: cond = cpu->regs.F.OF; break;
        case 1: cond = cpu->regs.F.CF; break;
        case 2: cond = cpu->regs.F.ZF; break;
        case 3: cond = cpu->regs.F.CF || cpu->regs.F.ZF; break;
        case 4: cond = cpu->regs.F.SF; break;
        case 5: cond = cpu->regs.F.get_PF(); break;
        case 6: cond = cpu->regs.F.SF != cpu->regs.F.OF; break;
        case 7: cond = cpu->regs.F.ZF || (cpu->regs.F.SF != cpu->regs.F.OF); break;
        default: cond = false; break;
    }
    if (opcode & 1) cond = !cond;
    if (cond) {
        // 32-bit code advances the FULL EIP: a rel8 that crosses a 64K boundary must borrow/carry
        // into the high half.
        cpu->regs.EIP = checked_near_branch_target(cpu, cpu->regs.EIP + disp);
        cpu->d.cyc += cyc(16, 3);
    } else cpu->d.cyc += cyc(4, 1);
}

// 80-83
template<variants V>
void core<V>::ins_grp1(core *cpu) {
    [[clang::always_inline]] ins_grp1_impl<-1, -1, rm_form::dynamic, -1>(cpu);
}

template<variants V>
template<i32 FixedOpcode, i32 FixedSubop, typename core<V>::rm_form Form, i32 FixedOsize,
         bool AssumeHostMmu>
void core<V>::ins_grp1_impl(core *cpu) {
    cpu->template prepare_modrm<Form>();
    const u32 opcode = FixedOpcode >= 0 ? static_cast<u32>(FixedOpcode) : cpu->d.opcode;
    const u32 aop = FixedSubop >= 0 ? static_cast<u32>(FixedSubop) : (cpu->d.modrm >> 3) & 7;
    const bool osize32 = FixedOsize >= 0 ? FixedOsize != 0 : cpu->d.osize32;
    if (opcode & 1) {
        if (osize32) {
            u32 b = (opcode == 0x83) ? static_cast<u32>(sign_extend<8>(cpu->immediate8())) : cpu->immediate32();
            if constexpr (Form == rm_form::memory) {
                if (aop == ALU_cmp) {
                    cpu->alu32(aop, cpu->template cached_read<u32, false, false, AssumeHostMmu>(cpu->d.ea_seg, cpu->d.ea_off), b);
                } else {
                    auto destination = cpu->template resolve_rmw<u32, false, AssumeHostMmu>(cpu->d.ea_seg, cpu->d.ea_off);
                    const auto result = cpu->template calculate_alu<u32>(aop, destination.value, b);
                    cpu->commit_rmw(destination, result.value);
                    cpu->commit_alu(result, aop);
                }
            } else if constexpr (Form == rm_form::dynamic) {
                if (!cpu->d.ea_is_reg) {
                    if (aop == ALU_cmp) {
                        cpu->alu32(aop, cpu->template cached_read<u32, false, false, AssumeHostMmu>(cpu->d.ea_seg, cpu->d.ea_off), b);
                    } else {
                        auto destination = cpu->template resolve_rmw<u32, false, AssumeHostMmu>(cpu->d.ea_seg, cpu->d.ea_off);
                        const auto result = cpu->template calculate_alu<u32>(aop, destination.value, b);
                        cpu->commit_rmw(destination, result.value);
                        cpu->commit_alu(result, aop);
                    }
                } else {
                    const u32 result = cpu->alu32(aop, cpu->template read_rm_form<u32, Form, false, AssumeHostMmu>(), b);
                    if (aop != ALU_cmp) cpu->template write_rm_form<u32, Form, AssumeHostMmu>(result);
                }
            } else {
                const u32 result = cpu->alu32(aop, cpu->template read_rm_form<u32, Form, false, AssumeHostMmu>(), b);
                if (aop != ALU_cmp) cpu->template write_rm_form<u32, Form, AssumeHostMmu>(result);
            }
        } else {
            u16 b = (opcode == 0x83) ? static_cast<u16>(sign_extend<8>(cpu->immediate8())) : cpu->immediate16();
            if constexpr (Form == rm_form::memory) {
                if (aop == ALU_cmp) {
                    cpu->alu16(aop, cpu->template cached_read<u16, false, false, AssumeHostMmu>(cpu->d.ea_seg, cpu->d.ea_off), b);
                } else {
                    auto destination = cpu->template resolve_rmw<u16, false, AssumeHostMmu>(cpu->d.ea_seg, cpu->d.ea_off);
                    const auto result = cpu->template calculate_alu<u16>(aop, destination.value, b);
                    cpu->commit_rmw(destination, result.value);
                    cpu->commit_alu(result, aop);
                }
            } else if constexpr (Form == rm_form::dynamic) {
                if (!cpu->d.ea_is_reg) {
                    if (aop == ALU_cmp) {
                        cpu->alu16(aop, cpu->template cached_read<u16, false, false, AssumeHostMmu>(cpu->d.ea_seg, cpu->d.ea_off), b);
                    } else {
                        auto destination = cpu->template resolve_rmw<u16, false, AssumeHostMmu>(cpu->d.ea_seg, cpu->d.ea_off);
                        const auto result = cpu->template calculate_alu<u16>(aop, destination.value, b);
                        cpu->commit_rmw(destination, result.value);
                        cpu->commit_alu(result, aop);
                    }
                } else {
                    const u16 result = cpu->alu16(aop, cpu->template read_rm_form<u16, Form, false, AssumeHostMmu>(), b);
                    if (aop != ALU_cmp) cpu->template write_rm_form<u16, Form, AssumeHostMmu>(result);
                }
            } else {
                const u16 result = cpu->alu16(aop, cpu->template read_rm_form<u16, Form, false, AssumeHostMmu>(), b);
                if (aop != ALU_cmp) cpu->template write_rm_form<u16, Form, AssumeHostMmu>(result);
            }
        }
    } else {
        u8 b = cpu->immediate8();
        if constexpr (Form == rm_form::memory) {
            if (aop == ALU_cmp) {
                cpu->alu8(aop, cpu->template cached_read<u8, false, false, AssumeHostMmu>(cpu->d.ea_seg, cpu->d.ea_off), b);
            } else {
                auto destination = cpu->template resolve_rmw<u8, false, AssumeHostMmu>(cpu->d.ea_seg, cpu->d.ea_off);
                const auto result = cpu->template calculate_alu<u8>(aop, destination.value, b);
                cpu->commit_rmw(destination, result.value);
                cpu->commit_alu(result, aop);
            }
        } else if constexpr (Form == rm_form::dynamic) {
            if (!cpu->d.ea_is_reg) {
                if (aop == ALU_cmp) {
                    cpu->alu8(aop, cpu->template cached_read<u8, false, false, AssumeHostMmu>(cpu->d.ea_seg, cpu->d.ea_off), b);
                } else {
                    auto destination = cpu->template resolve_rmw<u8, false, AssumeHostMmu>(cpu->d.ea_seg, cpu->d.ea_off);
                    const auto result = cpu->template calculate_alu<u8>(aop, destination.value, b);
                    cpu->commit_rmw(destination, result.value);
                    cpu->commit_alu(result, aop);
                }
            } else {
                const u8 result = cpu->alu8(aop, cpu->template read_rm_form<u8, Form, false, AssumeHostMmu>(), b);
                if (aop != ALU_cmp) cpu->template write_rm_form<u8, Form, AssumeHostMmu>(result);
            }
        } else {
            const u8 result = cpu->alu8(aop, cpu->template read_rm_form<u8, Form, false, AssumeHostMmu>(), b);
            if (aop != ALU_cmp) cpu->template write_rm_form<u8, Form, AssumeHostMmu>(result);
        }
    }
    if constexpr (Form == rm_form::dynamic)
        cpu->d.cyc += cpu->d.ea_is_reg ? cyc(4, 1) : cyc(17, 3);
    else
        cpu->d.cyc += Form == rm_form::reg ? cyc(4, 1) : cyc(17, 3);
}

// 84-85
template<variants V>
void core<V>::ins_test_rm_r(core *cpu) {
    [[clang::always_inline]] ins_test_rm_r_impl<-1, rm_form::dynamic, -1>(cpu);
}

template<variants V>
template<i32 FixedOpcode, typename core<V>::rm_form Form, i32 FixedOsize, bool GuardedRead>
void core<V>::ins_test_rm_r_impl(core *cpu) {
    cpu->template prepare_modrm<Form>();
    const u32 opcode = FixedOpcode >= 0 ? static_cast<u32>(FixedOpcode) : cpu->d.opcode;
    const bool osize32 = FixedOsize >= 0 ? FixedOsize != 0 : cpu->d.osize32;
    const u32 reg = (cpu->d.modrm >> 3) & 7;
    if (opcode & 1) {
        if (osize32) cpu->alu32(ALU_and, cpu->template read_rm_form<u32, Form, GuardedRead>(), *cpu->reg32[reg]);
        else cpu->alu16(ALU_and, cpu->template read_rm_form<u16, Form, GuardedRead>(), *cpu->reg16[reg]);
    } else {
        cpu->alu8(ALU_and, cpu->template read_rm_form<u8, Form, GuardedRead>(), *cpu->reg8[reg]);
    }
    if constexpr (Form == rm_form::dynamic)
        cpu->d.cyc += cpu->d.ea_is_reg ? cyc(3, 1) : cyc(9, 2);
    else
        cpu->d.cyc += Form == rm_form::reg ? cyc(3, 1) : cyc(9, 2);
}

// 86-87
template<variants V>
void core<V>::ins_xchg_rm_r(core *cpu) {
    [[clang::always_inline]] ins_xchg_rm_r_impl<-1, rm_form::dynamic, -1>(cpu);
}

template<variants V>
template<i32 FixedOpcode, typename core<V>::rm_form Form, i32 FixedOsize>
void core<V>::ins_xchg_rm_r_impl(core *cpu) {
    cpu->template prepare_modrm<Form>();
    const u32 opcode = FixedOpcode >= 0 ? static_cast<u32>(FixedOpcode) : cpu->d.opcode;
    const bool osize32 = FixedOsize >= 0 ? FixedOsize != 0 : cpu->d.osize32;
    const u32 reg = (cpu->d.modrm >> 3) & 7;
    if (opcode & 1) {
        if (osize32) {
            u32 *r = cpu->reg32[reg];
            if constexpr (Form == rm_form::memory) {
                auto access = cpu->template resolve_rmw<u32>(cpu->d.ea_seg, cpu->d.ea_off);
                const u32 tmp = access.value;
                cpu->commit_rmw(access, *r);
                *r = tmp;
            } else if constexpr (Form == rm_form::dynamic) {
                if (!cpu->d.ea_is_reg) {
                    auto access = cpu->template resolve_rmw<u32>(cpu->d.ea_seg, cpu->d.ea_off);
                    const u32 tmp = access.value;
                    cpu->commit_rmw(access, *r);
                    *r = tmp;
                } else {
                    const u32 tmp = cpu->template read_rm_form<u32, Form>();
                    cpu->template write_rm_form<u32, Form>(*r);
                    *r = tmp;
                }
            } else {
                const u32 tmp = cpu->template read_rm_form<u32, Form>();
                cpu->template write_rm_form<u32, Form>(*r);
                *r = tmp;
            }
        } else {
            u16 *r = cpu->reg16[reg];
            if constexpr (Form == rm_form::memory) {
                auto access = cpu->template resolve_rmw<u16>(cpu->d.ea_seg, cpu->d.ea_off);
                const u16 tmp = access.value;
                cpu->commit_rmw(access, *r);
                *r = tmp;
            } else if constexpr (Form == rm_form::dynamic) {
                if (!cpu->d.ea_is_reg) {
                    auto access = cpu->template resolve_rmw<u16>(cpu->d.ea_seg, cpu->d.ea_off);
                    const u16 tmp = access.value;
                    cpu->commit_rmw(access, *r);
                    *r = tmp;
                } else {
                    const u16 tmp = cpu->template read_rm_form<u16, Form>();
                    cpu->template write_rm_form<u16, Form>(*r);
                    *r = tmp;
                }
            } else {
                const u16 tmp = cpu->template read_rm_form<u16, Form>();
                cpu->template write_rm_form<u16, Form>(*r);
                *r = tmp;
            }
        }
    } else {
        u8 *r = cpu->reg8[reg];
        if constexpr (Form == rm_form::memory) {
            auto access = cpu->template resolve_rmw<u8>(cpu->d.ea_seg, cpu->d.ea_off);
            const u8 tmp = access.value;
            cpu->commit_rmw(access, *r);
            *r = tmp;
        } else if constexpr (Form == rm_form::dynamic) {
            if (!cpu->d.ea_is_reg) {
                auto access = cpu->template resolve_rmw<u8>(cpu->d.ea_seg, cpu->d.ea_off);
                const u8 tmp = access.value;
                cpu->commit_rmw(access, *r);
                *r = tmp;
            } else {
                const u8 tmp = cpu->template read_rm_form<u8, Form>();
                cpu->template write_rm_form<u8, Form>(*r);
                *r = tmp;
            }
        } else {
            const u8 tmp = cpu->template read_rm_form<u8, Form>();
            cpu->template write_rm_form<u8, Form>(*r);
            *r = tmp;
        }
    }
    if constexpr (Form == rm_form::dynamic)
        cpu->d.cyc += cpu->d.ea_is_reg ? cyc(4, 3) : cyc(17, 5);
    else
        cpu->d.cyc += Form == rm_form::reg ? cyc(4, 3) : cyc(17, 5);
}

// 88-8B
template<variants V>
void core<V>::ins_mov_rm_r(core *cpu) {
    cpu->fetch_modrm();
    switch (cpu->d.opcode & 3) {
        case 0: cpu->write_rm8(*cpu->reg8[(cpu->d.modrm >> 3) & 7]); break;
        case 1:
            if (cpu->d.osize32) cpu->write_rm32(*cpu->reg32[(cpu->d.modrm >> 3) & 7]);
            else cpu->write_rm16(*cpu->reg16[(cpu->d.modrm >> 3) & 7]);
            break;
        case 2: *cpu->reg8[(cpu->d.modrm >> 3) & 7] = cpu->read_rm8(); break;
        case 3:
            if (cpu->d.osize32) *cpu->reg32[(cpu->d.modrm >> 3) & 7] = cpu->read_rm32();
            else *cpu->reg16[(cpu->d.modrm >> 3) & 7] = cpu->read_rm16();
            break;
        default: break;
    }
    cpu->d.cyc += cpu->d.ea_is_reg ? cyc(2, 1) : cyc(9, 1);
}

static constexpr u8 MOV_META_SCALE_MASK = 0x03;
static constexpr u8 MOV_META_ADDRESS32 = 0x04;
static constexpr u8 MOV_META_SEG_SHIFT = 3;
static constexpr u8 MOV_META_HAS_BASE = 0x40;
static constexpr u8 MOV_META_HAS_INDEX = 0x80;

static constexpr u8 mov_meta_gpr_offset(u32 reg, bool byte) {
    return static_cast<u8>(byte ? (reg < 4 ? reg * 4 : (reg - 4) * 4 + 1) : reg * 4);
}

template<typename T>
[[gnu::always_inline]] static T mov_meta_gpr_load(const u8 *p) {
    T value;
    __builtin_memcpy(&value, p, sizeof(value));
    return value;
}

template<typename T>
[[gnu::always_inline]] static void mov_meta_gpr_store(u8 *p, T value) {
    __builtin_memcpy(p, &value, sizeof(value));
}

static_assert(std::is_standard_layout_v<REGS>);
static_assert(offsetof(REGS, EAX) == 0);
static_assert(offsetof(REGS, ECX) == offsetof(REGS, EAX) + 4);
static_assert(offsetof(REGS, EDX) == offsetof(REGS, EAX) + 8);
static_assert(offsetof(REGS, EBX) == offsetof(REGS, EAX) + 12);
static_assert(offsetof(REGS, ESP) == offsetof(REGS, EAX) + 16);
static_assert(offsetof(REGS, EBP) == offsetof(REGS, EAX) + 20);
static_assert(offsetof(REGS, ESI) == offsetof(REGS, EAX) + 24);
static_assert(offsetof(REGS, EDI) == offsetof(REGS, EAX) + 28);
static_assert(offsetof(REGS, AL) == offsetof(REGS, EAX));
static_assert(offsetof(REGS, CL) == offsetof(REGS, EAX) + 4);
static_assert(offsetof(REGS, DL) == offsetof(REGS, EAX) + 8);
static_assert(offsetof(REGS, BL) == offsetof(REGS, EAX) + 12);
static_assert(offsetof(REGS, AH) == offsetof(REGS, EAX) + 1);
static_assert(offsetof(REGS, CH) == offsetof(REGS, EAX) + 5);
static_assert(offsetof(REGS, DH) == offsetof(REGS, EAX) + 9);
static_assert(offsetof(REGS, BH) == offsetof(REGS, EAX) + 13);
static_assert(SEG_GS < 8);

template<variants V>
template<u8 Opcode, bool Osize32, bool Register, u8 MemoryGuard, bool FixedA32>
void core<V>::execute_cached_mov(core *cpu, const decoded_cell &cell) {
    static_assert(Opcode >= 0x88 && Opcode <= 0x8B);
    static_assert(MemoryGuard <= 2);
    static_assert(!FixedA32 ||
                  (!Register && MemoryGuard != 0 &&
                   ((Opcode & 1) == 0 || Osize32)));
    constexpr bool GuardedFlatPaged = MemoryGuard == 1;
    constexpr bool GuardedEdPaged = MemoryGuard == 2;
#if defined(PC_CI_RUNTIME_PROFILES)
    if (cpu->ci_profile) [[unlikely]] {
        cpu->ci_profile->mov_form[Opcode - 0x88][Osize32][Register][MemoryGuard]++;
        if constexpr (FixedA32) cpu->ci_profile->mov_fixed_a32[MemoryGuard]++;
    }
#endif

    constexpr u8 form = Opcode & 3;
    const u32 meta = cell.immediate0;
    u8 *const gprs = reinterpret_cast<u8 *>(&cpu->regs) + offsetof(REGS, EAX);
    const u8 operand_offset = static_cast<u8>(meta >> 16);

    if constexpr (Register) {
        const u8 rm_offset = static_cast<u8>(meta);
        if constexpr (form == 0)
            mov_meta_gpr_store<u8>(gprs + rm_offset,
                                    mov_meta_gpr_load<u8>(gprs + operand_offset));
        else if constexpr (form == 1) {
            if constexpr (Osize32)
                mov_meta_gpr_store<u32>(gprs + rm_offset,
                                        mov_meta_gpr_load<u32>(gprs + operand_offset));
            else mov_meta_gpr_store<u16>(gprs + rm_offset,
                                         mov_meta_gpr_load<u16>(gprs + operand_offset));
        } else if constexpr (form == 2)
            mov_meta_gpr_store<u8>(gprs + operand_offset,
                                   mov_meta_gpr_load<u8>(gprs + rm_offset));
        else {
            if constexpr (Osize32)
                mov_meta_gpr_store<u32>(gprs + operand_offset,
                                        mov_meta_gpr_load<u32>(gprs + rm_offset));
            else mov_meta_gpr_store<u16>(gprs + operand_offset,
                                         mov_meta_gpr_load<u16>(gprs + rm_offset));
        }
    } else {
        const decoded_ea &ea = cell.ea;
        u32 off = static_cast<u32>(ea.displacement);
        const u8 control = static_cast<u8>(meta >> 24);
        if constexpr (FixedA32) {
            if (control & MOV_META_HAS_BASE)
                off += mov_meta_gpr_load<u32>(gprs + static_cast<u8>(meta));
            if (control & MOV_META_HAS_INDEX) {
                const u32 index =
                    mov_meta_gpr_load<u32>(gprs + static_cast<u8>(meta >> 8));
                off += index << (control & MOV_META_SCALE_MASK);
            }
        } else {
            const bool address32 = control & MOV_META_ADDRESS32;
            if (control & MOV_META_HAS_BASE) {
                const u8 offset = static_cast<u8>(meta);
                off += address32 ? mov_meta_gpr_load<u32>(gprs + offset)
                                 : mov_meta_gpr_load<u16>(gprs + offset);
            }
            if (control & MOV_META_HAS_INDEX) {
                const u8 offset = static_cast<u8>(meta >> 8);
                const u32 index = address32 ? mov_meta_gpr_load<u32>(gprs + offset)
                                            : mov_meta_gpr_load<u16>(gprs + offset);
                off += index << (control & MOV_META_SCALE_MASK);
            }
            if (!address32) off &= 0xFFFF;
        }
        const u32 seg = (control >> MOV_META_SEG_SHIFT) & 7u;
        if constexpr (FixedA32) __builtin_assume(cpu->d.asize32);

#if defined(PC_CI_RUNTIME_PROFILES)
        if (cpu->ci_profile) [[unlikely]] {
            constexpr bool write = form < 2;
            constexpr u32 size = form == 0 || form == 2 ? 1u : Osize32 ? 4u : 2u;
            constexpr u32 op_index = Opcode - 0x88;
            u32 shape = 0;
            bool flat = GuardedFlatPaged || GuardedEdPaged;
            if constexpr (MemoryGuard == 0) {
                const bool common = cpu->software_mmu_enabled &&
                    (cpu->regs.CR0 & 0x80000000u) && cpu->cpl() == 3 &&
                    !(traits::isa486 && (cpu->regs.CR0 & 0x00040000u) && cpu->regs.F.AC);
                flat = write ? cpu->segd[seg].flat_write : cpu->segd[seg].flat;
                const bool ed = cpu->segd[seg].ed && cpu->segd[seg].base == 0 && cpu->segd[seg].db &&
                    (!write || cpu->segd[seg].wr);
                shape = common && flat ? 1u : common && ed ? 2u : 3u;
            }
            cpu->ci_profile->mov_memory_shape[write][shape]++;

            const u32 ea_shape = (ea.base != 0xFF ? 1u : 0u) |
                                 (ea.index != 0xFF ? 2u : 0u) |
                                 (ea.displacement != 0 ? 4u : 0u);
            cpu->ci_profile->mov_ea_shape[op_index][ea.address32][ea_shape]++;
            const u32 ea_form = (ea.base != 0xFF ? 1u : 0u) |
                                (ea.index != 0xFF ? 2u : 0u);
            const u32 segment_provenance = cell.seg_override < 0
                ? (ea.default_seg == SEG_SS ? 1u : 0u)
                : 2u + (static_cast<u32>(cell.seg_override) & 7u);
            cpu->ci_profile->mov_ea_joint[op_index][Osize32][MemoryGuard][ea.address32]
                                         [ea_form][ea.displacement != 0]
                                         [segment_provenance]++;
            cpu->ci_profile->mov_ea_register[op_index][0][ea.base == 0xFF ? 8u : ea.base]++;
            cpu->ci_profile->mov_ea_register[op_index][1][ea.index == 0xFF ? 8u : ea.index]++;
            const i32 displacement = ea.displacement;
            const u32 displacement_class = displacement == 0 ? 0u :
                displacement >= -128 && displacement <= 127 ? 1u : 2u;
            cpu->ci_profile->mov_ea_displacement[op_index][displacement_class]++;
            if (ea.index != 0xFF) cpu->ci_profile->mov_ea_scale[op_index][ea.scale]++;
            cpu->ci_profile->mov_ea_segment[op_index][seg & 7u]++;
            const u32 linear = flat ? off : cpu->phys(seg, off);
            cpu->ci_profile->mov_ea_page_shape[op_index][!cpu->one_page(linear, off, size)]++;
        }
#endif


        if constexpr (form == 0)
            cpu->template cached_write<u8, GuardedFlatPaged, GuardedEdPaged, false, false, FixedA32>(
                seg, off, mov_meta_gpr_load<u8>(gprs + operand_offset));
        else if constexpr (form == 1) {
            if constexpr (Osize32)
                cpu->template cached_write<u32, GuardedFlatPaged, GuardedEdPaged,
                             false, false, FixedA32>(
                    seg, off, mov_meta_gpr_load<u32>(gprs + operand_offset));
            else cpu->template cached_write<u16, GuardedFlatPaged, GuardedEdPaged,
                              false, false, FixedA32>(
                seg, off, mov_meta_gpr_load<u16>(gprs + operand_offset));
        } else if constexpr (form == 2)
            mov_meta_gpr_store<u8>(gprs + operand_offset,
                cpu->template cached_read<u8, GuardedFlatPaged, GuardedEdPaged,
                            false, false, FixedA32>(seg, off));
        else {
            if constexpr (Osize32)
                mov_meta_gpr_store<u32>(gprs + operand_offset,
                    cpu->template cached_read<u32, GuardedFlatPaged, GuardedEdPaged,
                                false, false, FixedA32>(seg, off));
            else mov_meta_gpr_store<u16>(gprs + operand_offset,
                cpu->template cached_read<u16, GuardedFlatPaged, GuardedEdPaged,
                            false, false, FixedA32>(seg, off));
        }
    }

    if constexpr (!(traits::timing_p5 || traits::timing_p6))
        cpu->d.cyc += Register ? cyc(2, 1) : cyc(9, 1);
}

// 8C / 8E
template<variants V>
void core<V>::ins_mov_rm_seg(core *cpu) {
    cpu->fetch_modrm();
    u32 srf = (cpu->d.modrm >> 3) & 7;
    // 286: sregs 4-7 all #UD. 386: 4=FS 5=GS valid; 6/7 #UD. mov cs,rm (8E /1) always #UD on 286+.
    if (traits::isa286) {
        bool bad = traits::isa386 ? (srf >= 6) : (srf >= 4);
        if (bad || (cpu->d.opcode == 0x8E && srf == 1)) cpu->fault(6);
    }
    u32 sidx = (traits::isa386 && srf >= 4) ? srf : (srf & 3); // 808x aliases sregs 4-7 to 0-3
    u16 *segp = sidx >= 4 ? (sidx == 4 ? &cpu->regs.FS : &cpu->regs.GS) : cpu->sreg[sidx];
    if (cpu->d.opcode == 0x8C) {
        if (cpu->d.osize32 && (cpu->d.modrm >> 6) == 3) *cpu->reg32[cpu->d.modrm & 7] = *segp; // zero-extend to r32
        else cpu->write_rm16(*segp);
        cpu->d.cyc += cpu->d.ea_is_reg ? 2 : 9;
    } else {
        cpu->set_seg(sidx, cpu->read_rm16(), true);
        if (sidx == SEG_SS) cpu->interrupt_inhibit = true;
        cpu->d.cyc += cpu->d.ea_is_reg ? 2 : 8;
    }
}

// 8D
template<variants V>
void core<V>::ins_lea(core *cpu) {
    cpu->fetch_modrm();
    if (cpu->d.ea_is_reg && traits::isa286) cpu->fault(6);
    u32 ea = cpu->d.ea_off;
    if (cpu->d.osize32) *cpu->reg32[(cpu->d.modrm >> 3) & 7] = ea;
    else *cpu->reg16[(cpu->d.modrm >> 3) & 7] = ea & 0xFFFF;
    cpu->d.cyc += cyc(2, 1);
}

// 8F
template<variants V>
void core<V>::ins_pop_rm(core *cpu) {
    [[clang::always_inline]] ins_pop_rm_impl<false>(cpu);
}

template<variants V>
template<bool GuardedFlatHost>
void core<V>::ins_pop_rm_impl(core *cpu) {
    if (cpu->d.has_lock && traits::isa386) cpu->fault(6); // POP is never lockable; #UD outranks the pop
    if constexpr (traits::isa386) {
        // POP's unusual EA rule: an ESP-based destination observes the post-pop value.
        cpu->fetch_modrm();
        if (((cpu->d.modrm >> 3) & 7) != 0) cpu->fault(6);
        const SEGD stack_cache = cpu->segd[SEG_SS];
        u32 stack_esp = cpu->regs.ESP;
        const u32 stack_off = GuardedFlatHost || stack_cache.db
                                  ? stack_esp
                                  : static_cast<u16>(stack_esp);
        const u32 width = cpu->d.osize32 ? 4 : 2;
        if (!cpu->d.ea_is_reg && cpu->d.asize32 && cpu->d.ea_uses_esp) cpu->d.ea_off += width;

        if (cpu->d.osize32) {
            const u32 value = GuardedFlatHost
                                  ? cpu->template cached_read<u32, true, false, true, true>(SEG_SS, stack_esp)
                                  : cpu->template staged_stack_read<u32>(stack_cache, stack_off);
            if (GuardedFlatHost || stack_cache.db) stack_esp += 4;
            else stack_esp = (stack_esp & 0xFFFF0000u) |
                             static_cast<u16>(stack_esp + 4);
            if (cpu->d.ea_is_reg) {
                // POP ESP: the popped value, not the ordinary post-pop pointer, is final.
                if ((cpu->d.modrm & 7) == 4) cpu->regs.ESP = value;
                else { *cpu->reg32[cpu->d.modrm & 7] = value; cpu->regs.ESP = stack_esp; }
            } else {
                auto destination = cpu->template resolve_write<u32, GuardedFlatHost, GuardedFlatHost>(
                    cpu->d.ea_seg, cpu->d.ea_off);
                cpu->commit_rmw(destination, value);
                cpu->regs.ESP = stack_esp;
            }
        } else {
            const u16 value = GuardedFlatHost
                                  ? cpu->template cached_read<u16, true, false, true, true>(SEG_SS, stack_esp)
                                  : cpu->template staged_stack_read<u16>(stack_cache, stack_off);
            if (GuardedFlatHost || stack_cache.db) stack_esp += 2;
            else stack_esp = (stack_esp & 0xFFFF0000u) |
                             static_cast<u16>(stack_esp + 2);
            if (cpu->d.ea_is_reg) {
                cpu->regs.ESP = stack_esp;
                *cpu->reg16[cpu->d.modrm & 7] = value; // POP SP overwrites only post-pop SP's low half
            } else {
                auto destination = cpu->template resolve_write<u16, GuardedFlatHost, GuardedFlatHost>(
                    cpu->d.ea_seg, cpu->d.ea_off);
                cpu->commit_rmw(destination, value);
                cpu->regs.ESP = stack_esp;
            }
        }
    } else if (cpu->d.osize32) {
        u32 v = cpu->pop32();
        cpu->fetch_modrm();
        if (traits::isa286 && ((cpu->d.modrm >> 3) & 7) != 0) cpu->fault(6);
        cpu->write_rm32(v);
    } else if (traits::isa286) {
        cpu->fetch_modrm(); // 286: the reg-field #UD outranks the stack-boundary #GP
        if (((cpu->d.modrm >> 3) & 7) != 0) cpu->fault(6);
        cpu->write_rm16(cpu->pop16());
    } else {
        u16 v = cpu->pop16();
        cpu->fetch_modrm();
        cpu->write_rm16(v);
    }
    cpu->d.cyc += cpu->d.ea_is_reg ? cyc(8, 1) : cyc(17, 5);
}

// 90-97
template<variants V>
void core<V>::ins_xchg_ax_r(core *cpu) {
    if (cpu->d.osize32) {
        u32 *r = cpu->reg32[cpu->d.opcode & 7];
        u32 tmp = cpu->regs.EAX;
        cpu->regs.EAX = *r;
        *r = tmp;
    } else {
        u16 *r = cpu->reg16[cpu->d.opcode & 7];
        u16 tmp = cpu->regs.AX;
        cpu->regs.AX = *r;
        *r = tmp;
    }
    cpu->d.cyc += 3;
}

template<variants V>
void core<V>::ins_cbw(core *cpu) {
    if (cpu->d.osize32) cpu->regs.EAX = static_cast<u32>(sign_extend<16>(cpu->regs.AX)); // CWDE
    else cpu->regs.AX = static_cast<u16>(sign_extend<8>(cpu->regs.AL));
    cpu->d.cyc += 2;
}

template<variants V>
void core<V>::ins_cwd(core *cpu) {
    if (cpu->d.osize32) cpu->regs.EDX = (cpu->regs.EAX & 0x80000000u) ? 0xFFFFFFFFu : 0; // CDQ
    else cpu->regs.DX = (cpu->regs.AX & 0x8000) ? 0xFFFF : 0;
    cpu->d.cyc += 5;
}

template<variants V>
void core<V>::ins_call_far(core *cpu) {
    u32 new_off = cpu->d.osize32 ? cpu->immediate32() : cpu->immediate16();
    u16 new_cs = cpu->immediate16();
    cpu->far_transfer(new_cs, new_off, true, static_cast<u32>(cpu->d.start_IP) + cpu->d.fetched);
}

// Busy bit in a TSS descriptor's access byte: type 0x9<->0xB / 0x1<->0x3.
template<variants V>
void core<V>::tss_set_busy(u16 sel, bool busy) {
    u32 a = regs.GDTR.base + (sel & 0xFFF8u) + 5;
    u8 acc = sys_rd8(a & traits::addr_mask);
    sys_wr8(a & traits::addr_mask, busy ? (acc | 0x02) : (acc & ~0x02));
}

// TSS state lives at its linear base and is translated as supervisor data.
template<variants V>
void core<V>::task_switch(u16 tss_sel, i32 src, u32 ret_eip,
                          bool push_error, u32 error_code) {
    restart_eip_only = true;
    auto rl32 = [&](u32 a) { return sys_rd32(a); };
    auto rl16 = [&](u32 a) { return sys_rd16(a); };
    auto wl32 = [&](u32 a, u32 v) { sys_wr32(a, v); };
    auto wl16 = [&](u32 a, u16 v) { sys_wr16(a, v); };
    struct staged_system_byte {
        u32 physical{};
        u8 value{};
        bool valid{};
    };
    struct staged_system_dword {
        u32 physical[4]{};
        u32 value{};
        bool valid{};
    };
    const auto stage_system_byte = [&](u32 linear) {
        staged_system_byte out;
        out.physical = xlate(linear & traits::addr_mask, true, true);
        out.value = call_out(read8, out.physical);
        out.valid = true;
        return out;
    };
    const auto commit_system_byte = [&](const staged_system_byte &target, u8 value) {
        if (!target.valid) return;
        note_code_write(target.physical, 1);
        call_out(write8, target.physical, value);
    };
    const auto stage_system_dword = [&](u32 linear) {
        staged_system_dword out;
        for (u32 i = 0; i < 4; i++) {
            out.physical[i] = xlate((linear + i) & traits::addr_mask, true, true);
            out.value |= static_cast<u32>(call_out(read8, out.physical[i])) << (i * 8);
        }
        out.valid = true;
        return out;
    };
    const auto commit_system_dword = [&](const staged_system_dword &target, u32 value) {
        if (!target.valid) return;
        for (u32 i = 0; i < 4; i++) {
            note_code_write(target.physical[i], 1);
            call_out(write8, target.physical[i], static_cast<u8>(value >> (i * 8)));
        }
    };

    if (src == 2) tss_sel = static_cast<u16>(rl16(regs.TR.base)); // IRET: incoming task is the back-link

    u8 nd[8];
    if (tss_sel & 4) fault_err(13, tss_sel & 0xFFFC); // a TSS always lives in the GDT
    read_desc_checked(tss_sel, nd, 13);
    u8 ntype = nd[5] & 0x1F;
    // must be a TSS: available or busy, 286 or 386 form. An IRET back-link reaches a busy one, a
    // JMP/CALL an available one.
    if (ntype != 0x01 && ntype != 0x03 && ntype != 0x09 && ntype != 0x0B)
        fault_err(13, tss_sel & 0xFFFC);
    bool nd32 = (ntype == 0x09 || ntype == 0x0B);
    if (!(nd[5] & 0x80)) fault_err(11, tss_sel & 0xFFFC); // TSS not present -> #NP
    // the TSS must be big enough to hold the state about to be read out of it, else #TS(selector)
    { u32 nlim = nd[0] | (nd[1] << 8) | ((nd[6] & 0x0F) << 16);
      if (nd[6] & 0x80) nlim = (nlim << 12) | 0xFFF;
      if (nlim < (nd32 ? 0x67u : 0x2Bu)) fault_err(10, tss_sel & 0xFFFC); }
    u32 nbase = nd[2] | (nd[3] << 8) | (nd[4] << 16) | (static_cast<u32>(nd[7]) << 24);
    u32 ncur = regs.TR.base;
    const u16 old_tr_sel = regs.TR.sel;

    bool od32 = true;
    {
        u8 od[8];
        read_desc(regs.TR.sel, od);
        od32 = ((od[5] & 0x0F) == 0x09 || (od[5] & 0x0F) == 0x0B);
    }

    staged_system_dword old_busy{};
    staged_system_dword new_busy{};
    staged_system_byte backlink_lo{};
    staged_system_byte backlink_hi{};
    const auto busy_linear = [&](u16 sel) {
        // Pentium updates Busy as a write-intent operation on the descriptor's high dword. This
        // differs observably from the byte-sized application-segment Accessed update: a protected
        // GDT page reports CR2 at descriptor+4, not at the Access byte at descriptor+5.
        return (regs.GDTR.base + (sel & 0xFFF8u) + 4) & traits::addr_mask;
    };
    if (src == 0 || src == 2) old_busy = stage_system_dword(busy_linear(old_tr_sel));
    if (src == 0 || src == 1) new_busy = stage_system_dword(busy_linear(tss_sel));
    if (src == 1) {
        backlink_lo = stage_system_byte(nbase);
        backlink_hi = stage_system_byte((nbase + 1) & traits::addr_mask);
    }

    u32 out_fl = (regs.F.pack() & (traits::eflags_mask32 | 0x00030000u)) | 0x0002u;
    if (src == 2) out_fl &= ~0x00004000u; // leaving a nested task clears its saved NT
    if (od32) {
        wl32(ncur + 0x20, ret_eip); wl32(ncur + 0x24, out_fl);
        wl32(ncur + 0x28, regs.EAX); wl32(ncur + 0x2C, regs.ECX); wl32(ncur + 0x30, regs.EDX); wl32(ncur + 0x34, regs.EBX);
        wl32(ncur + 0x38, regs.ESP); wl32(ncur + 0x3C, regs.EBP); wl32(ncur + 0x40, regs.ESI); wl32(ncur + 0x44, regs.EDI);
        wl16(ncur + 0x48, regs.ES); wl16(ncur + 0x4C, regs.CS); wl16(ncur + 0x50, regs.SS);
        wl16(ncur + 0x54, regs.DS); wl16(ncur + 0x58, regs.FS); wl16(ncur + 0x5C, regs.GS);
    } else {
        wl16(ncur + 0x0E, static_cast<u16>(ret_eip)); wl16(ncur + 0x10, static_cast<u16>(out_fl));
        wl16(ncur + 0x12, regs.AX); wl16(ncur + 0x14, regs.CX); wl16(ncur + 0x16, regs.DX); wl16(ncur + 0x18, regs.BX);
        wl16(ncur + 0x1A, regs.SP); wl16(ncur + 0x1C, regs.BP); wl16(ncur + 0x1E, regs.SI); wl16(ncur + 0x20, regs.DI);
        wl16(ncur + 0x22, regs.ES); wl16(ncur + 0x24, regs.CS); wl16(ncur + 0x26, regs.SS); wl16(ncur + 0x28, regs.DS);
    }

    // Descriptor/LDT qualification faults are new-task faults, but a fault fetching the incoming
    // fixed state still attempts delivery in the prior environment.
    u32 n_eip, n_fl, n_eax, n_ecx, n_edx, n_ebx, n_esp, n_ebp, n_esi, n_edi, n_cr3 = regs.CR3;
    u16 n_es, n_cs, n_ss, n_ds, n_fs = 0, n_gs = 0, n_ldt;
    if (nd32) {
        n_cr3 = rl32(nbase + 0x1C); n_eip = rl32(nbase + 0x20); n_fl = rl32(nbase + 0x24);
        n_eax = rl32(nbase + 0x28); n_ecx = rl32(nbase + 0x2C); n_edx = rl32(nbase + 0x30); n_ebx = rl32(nbase + 0x34);
        n_esp = rl32(nbase + 0x38); n_ebp = rl32(nbase + 0x3C); n_esi = rl32(nbase + 0x40); n_edi = rl32(nbase + 0x44);
        n_es = rl16(nbase + 0x48); n_cs = rl16(nbase + 0x4C); n_ss = rl16(nbase + 0x50);
        n_ds = rl16(nbase + 0x54); n_fs = rl16(nbase + 0x58); n_gs = rl16(nbase + 0x5C); n_ldt = rl16(nbase + 0x60);
    } else {
        n_eip = rl16(nbase + 0x0E); n_fl = rl16(nbase + 0x10);
        n_eax = rl16(nbase + 0x12); n_ecx = rl16(nbase + 0x14); n_edx = rl16(nbase + 0x16); n_ebx = rl16(nbase + 0x18);
        n_esp = rl16(nbase + 0x1A); n_ebp = rl16(nbase + 0x1C); n_esi = rl16(nbase + 0x1E); n_edi = rl16(nbase + 0x20);
        n_es = rl16(nbase + 0x22); n_cs = rl16(nbase + 0x24); n_ss = rl16(nbase + 0x26); n_ds = rl16(nbase + 0x28);
        n_ldt = rl16(nbase + 0x2A);
    }
    if (src == 1) n_fl |= 0x00004000u; // CALL/INT into the new task sets its NT

    // Load the incoming task state, Intel step 9. This is not yet the architectural commit:
    // faults through the Busy/backlink sequence below are still delivered in the old environment.
    regs.TR.sel = tss_sel; regs.TR.base = nbase;
    { u32 lim = nd[0] | (nd[1] << 8) | ((nd[6] & 0x0F) << 16); regs.TR.limit = (nd[6] & 0x80) ? ((lim << 12) | 0xFFF) : lim; }
    regs.CR0 |= 0x08; // TS set on every task switch (guards FPU state)
    native_sync_ts();
    if (nd32 && (regs.CR0 & 0x80000000u)) write_cr3(n_cr3);

    if (nd32) { // 32-bit TSS: full registers
        regs.EAX = n_eax; regs.ECX = n_ecx; regs.EDX = n_edx; regs.EBX = n_ebx;
        regs.ESP = n_esp; regs.EBP = n_ebp; regs.ESI = n_esi; regs.EDI = n_edi;
        regs.F.unpack(n_fl & (traits::eflags_mask32 | 0x00030000u));
    } else { // 16-bit TSS: 16-bit halves load; the 386 fills the upper 16 bits of every GPR with 1s
        regs.EAX = 0xFFFF0000u | (n_eax & 0xFFFFu); regs.ECX = 0xFFFF0000u | (n_ecx & 0xFFFFu);
        regs.EDX = 0xFFFF0000u | (n_edx & 0xFFFFu); regs.EBX = 0xFFFF0000u | (n_ebx & 0xFFFFu);
        regs.ESP = 0xFFFF0000u | (n_esp & 0xFFFFu); regs.EBP = 0xFFFF0000u | (n_ebp & 0xFFFFu);
        regs.ESI = 0xFFFF0000u | (n_esi & 0xFFFFu); regs.EDI = 0xFFFF0000u | (n_edi & 0xFFFFu);
        regs.F.unpack(n_fl & 0x00007FD5u); // 16-bit TSS: upper word of EFLAGS is zeroed (VM/RF cleared)
    }
#if defined(PC_CI_RUNTIME_PROFILES)
    if (flag_profile) [[unlikely]] flag_profile->overwrite(FP_ALL);
#endif

    rf_pending_clear = regs.F.RF;
    regs.EIP = nd32 ? n_eip : (n_eip & 0xFFFF);

    // Raw selectors and LDTR are part of the incoming step-9 image.
    regs.ES = n_es; regs.CS = n_cs; regs.SS = n_ss;
    regs.DS = n_ds; regs.FS = n_fs; regs.GS = n_gs;
    regs.LDTR.sel = n_ldt;
    regs.LDTR.base = 0;
    regs.LDTR.limit = 0;

    // Intel steps 10-13. The switch commits only after this Busy/backlink sequence succeeds.
    if (src == 0) { // JMP: release old, claim new
        commit_system_dword(old_busy, old_busy.value & ~0x00000200u);
        commit_system_dword(new_busy, new_busy.value | 0x00000200u);
    } else if (src == 1) { // CALL/INT: link to old, claim new; old remains busy
        commit_system_byte(backlink_lo, static_cast<u8>(old_tr_sel));
        commit_system_byte(backlink_hi, static_cast<u8>(old_tr_sel >> 8));
        commit_system_dword(new_busy, new_busy.value | 0x00000200u);
    } else { // IRET: release old; incoming TSS is already busy and remains so
        commit_system_dword(old_busy, old_busy.value & ~0x00000200u);
    }

    // Commit point: subsequent descriptor qualification faults are delivered in the new task.
    for (u32 s = 0; s < 6; s++) {
        segd[s] = {};
        segd[s].wr = false;
        segd[s].flat = segd[s].flat_write = false;
        segd[s].valid = false;
    }
    invalidate_stack_cache();
    if (cached_chain_active) cached_chain_host_mmu = false;
    start_regs.CS = regs.CS;
    start_regs.EIP = regs.EIP;
    restart_eip_only = true;
    native_mask_refresh();

    // Qualify LDTR, then the segment caches. These are task-switch checks, not ordinary MOV-Sreg
    // checks: malformed selectors raise #TS, a not-present SS raises #SS, and a not-present LDT
    // raises #TS.
    if (n_ldt & 0xFFF8u) {
        if (n_ldt & 4) fault_err(10, n_ldt & 0xFFFC);
        u8 lb[8];
        read_desc_checked(n_ldt, lb, 10);
        if ((lb[5] & 0x1F) != 0x02 || !(lb[5] & 0x80))
            fault_err(10, n_ldt & 0xFFFC);
        regs.LDTR.base = lb[2] | (lb[3] << 8) | (lb[4] << 16) |
                         (static_cast<u32>(lb[7]) << 24);
        u32 ll = lb[0] | (lb[1] << 8) | ((lb[6] & 0x0F) << 16);
        regs.LDTR.limit = (lb[6] & 0x80) ? ((ll << 12) | 0xFFF) : ll;
    }
    start_regs.CS = regs.CS;
    start_regs.EIP = regs.EIP;
    restart_eip_only = true;

    if (regs.F.VM) {
        // Virtual-8086 tasks use real-mode segment caches and CPL 3.
        set_seg(SEG_SS, n_ss); set_seg(SEG_DS, n_ds); set_seg(SEG_ES, n_es);
        set_seg(SEG_FS, n_fs); set_seg(SEG_GS, n_gs); set_seg(SEG_CS, n_cs);
    } else {
        const u8 new_cpl = n_cs & 3;
        const auto qualify_task_seg = [&](u32 idx, u16 sel) {
            const bool is_cs = idx == SEG_CS;
            const bool is_ss = idx == SEG_SS;
            if (!(sel & 0xFFFCu)) {
                if (is_cs || is_ss) fault_err(10, sel & 0xFFFC);
                return; // null DS/ES/FS/GS stays unusable
            }

            u8 b[8];
            read_desc_checked(sel, b, 10);
            const bool application = (b[5] & 0x10) != 0;
            const bool code = (b[5] & 0x08) != 0;
            const bool conforming = code && (b[5] & 0x04);
            const bool readable_or_writable = (b[5] & 0x02) != 0;
            const u8 dpl = (b[5] >> 5) & 3;
            const u8 rpl = sel & 3;

            if (is_ss) {
                if (!application || code || !readable_or_writable ||
                    dpl != new_cpl || rpl != new_cpl)
                    fault_err(10, sel & 0xFFFC);
            } else if (is_cs) {
                if (!application || !code ||
                    (!conforming && dpl != rpl) || (conforming && dpl > rpl))
                    fault_err(10, sel & 0xFFFC);
            } else {
                if (!application || (code && !readable_or_writable) ||
                    (!conforming && (rpl > dpl || new_cpl > dpl)))
                    fault_err(10, sel & 0xFFFC);
            }

            if (!(b[5] & 0x80))
                fault_err(is_ss ? 12 : 11, sel & 0xFFFC);
            mark_accessed(sel, b);
            segd[idx] = descriptor_cache(sel, b);
        };

        // Pentium/Bochs qualification order. The raw selector bank is already complete, so an
        // early fault merely leaves the not-yet-qualified caches unusable.
        qualify_task_seg(SEG_SS, n_ss);
        qualify_task_seg(SEG_DS, n_ds); qualify_task_seg(SEG_ES, n_es);
        qualify_task_seg(SEG_FS, n_fs); qualify_task_seg(SEG_GS, n_gs);
        qualify_task_seg(SEG_CS, n_cs);
    }

    native_mask_refresh();
    start_regs.CS = regs.CS;
    start_regs.EIP = regs.EIP;
    restart_eip_only = true;

    // An exception delivered through a task gate copies its error code to the new task's stack.
    // Width follows the TSS kind, not SS.B.
    if (push_error) {
        const SEGD stack_cache = segd[SEG_SS];
        u32 stack_esp = regs.ESP;
        if (nd32) staged_stack_push(stack_cache, stack_esp, error_code);
        else staged_stack_push(stack_cache, stack_esp, static_cast<u16>(error_code));
        regs.ESP = stack_esp;
    }

    // The final task-switch check occurs after an optional error-code push. Its #GP belongs to
    // the new task and the successful push remains visible.
    if (regs.EIP > segd[SEG_CS].limit) fault_err(13, 0);

    request_pending_interrupt_boundary();
}

// Real mode: CS base tracks the selector, no checks.
template<variants V>
void core<V>::far_transfer(u16 sel, u32 off, bool is_call, u32 ret_off) {
    far_access<-1> a{this};
    far_transfer_body(a, sel, off, is_call, ret_off);
}

template<variants V>
template<i32 FixedOsize>
void core<V>::far_transfer_body(far_access<FixedOsize> &a, u16 sel, u32 off, bool is_call, u32 ret_off) {
    if (!(traits::isa386 && (regs.CR0 & 1)) || regs.F.VM) {
        u32 frame_esp = regs.ESP;
        if (is_call) {
            if constexpr (traits::isa386) {
                const SEGD stack_cache = segd[SEG_SS];
                if (a.osize32()) {
                    a.template push<>(stack_cache, frame_esp, static_cast<u32>(regs.CS));
                    a.template push<>(stack_cache, frame_esp, ret_off);
                } else {
                    a.template push<>(stack_cache, frame_esp, regs.CS);
                    a.template push<>(stack_cache, frame_esp, static_cast<u16>(ret_off));
                }
            } else {
                push16(regs.CS);
                push16(static_cast<u16>(ret_off));
            }
        }
        a.prepare();
        set_seg(SEG_CS, sel);
        if constexpr (traits::isa386) {
            if (is_call) regs.ESP = frame_esp;
        }
        regs.EIP = a.osize32() ? off : (off & 0xFFFF);
        a.charge(is_call ? 28 : 15);
        return;
    }
    u8 cpl = this->cpl(); // CPL, not regs.CS&3: stale after real->PM switch without CS reload
    u8 rpl = sel & 3;
    if (!(sel & 0xFFFC)) a.fault_err(13, 0); // null selector
    u32 tlim = (sel & 4) ? regs.LDTR.limit : regs.GDTR.limit;
    if (static_cast<u32>(sel & 0xFFF8) + 7 > tlim) a.fault_err(13, sel & 0xFFFC);
    u8 b[8];
    a.descriptor(sel, b);
    if (b[5] & 0x10) { // application segment: must be executable (a code segment)
        if (!(b[5] & 0x08)) a.fault_err(13, sel & 0xFFFC); // data segment: not callable
        u8 dpl = (b[5] >> 5) & 3;
        bool conforming = (b[5] & 0x04) != 0;
        if (conforming) { if (dpl > cpl) a.fault_err(13, sel & 0xFFFC); }
        else { if (rpl > cpl || dpl != cpl) a.fault_err(13, sel & 0xFFFC); }
        if (!(b[5] & 0x80)) a.fault_err(11, sel & 0xFFFC); // not present
        bool db = (b[6] & 0x40) != 0;
        u32 lim = b[0] | (b[1] << 8) | ((b[6] & 0x0F) << 16);
        if (b[6] & 0x80) lim = (lim << 12) | 0xFFF;
        u32 tgt = db ? off : (off & 0xFFFF);
        if (tgt > lim) a.fault_err(13, 0);
        u32 frame_esp = regs.ESP;
        if (is_call) {
            const SEGD stack_cache = segd[SEG_SS];
            if (a.osize32()) {
                a.template push<>(stack_cache, frame_esp, static_cast<u32>(regs.CS));
                a.template push<>(stack_cache, frame_esp, ret_off);
            } else {
                a.template push<>(stack_cache, frame_esp, regs.CS);
                a.template push<>(stack_cache, frame_esp, static_cast<u16>(ret_off));
            }
        }
        const u16 target_cs = (sel & 0xFFFC) | cpl;
        const SEGD target_cs_cache = descriptor_cache(target_cs, b);
        // Descriptor.A follows the sequential return-frame writes. A fault here retains those
        // RAM effects.
        a.accessed(target_cs, b);
        a.before_commit(target_cs_cache.limit != 0xFFFFFFFFu);
        if (is_call) regs.ESP = frame_esp;
        regs.CS = target_cs;
        segd[SEG_CS] = target_cs_cache;
        regs.EIP = tgt;
        native_mask_refresh();
        a.charge(is_call ? 28 : 15);
        return;
    }
    // system descriptor: call gate, TSS descriptor (direct task switch), or task gate.
    u8 type = b[5] & 0x0F;
    if (type == 0x01 || type == 0x09 || type == 0x0B) { // TSS descriptor: CALL/JMP switches tasks
        if (b[5] & 0x02) a.fault_err(13, sel & 0xFFFC); // already-busy TSS can't be entered afresh
        a.task(sel, is_call ? 1 : 0, ret_off);
        return;
    }
    if (type == 0x05) { // task gate: switch to the TSS the gate names
        if ((b[5] >> 5 & 3) < cpl || (b[5] >> 5 & 3) < rpl) a.fault_err(13, sel & 0xFFFC); // gate DPL check
        if (!(b[5] & 0x80)) a.fault_err(11, sel & 0xFFFC);
        a.task(b[2] | (b[3] << 8), is_call ? 1 : 0, ret_off);
        return;
    }
    if (type != 0x0C && type != 0x04) a.fault_err(13, sel & 0xFFFC);
    bool gate32 = (type == 0x0C);
    u8 gate_dpl = (b[5] >> 5) & 3;
    if (cpl > gate_dpl || rpl > gate_dpl) a.fault_err(13, sel & 0xFFFC); // gate access privilege
    if (!(b[5] & 0x80)) a.fault_err(11, sel & 0xFFFC); // gate not present
    u16 dsel = b[2] | (b[3] << 8);
    u32 doff = b[0] | (b[1] << 8);
    if (gate32) doff |= (b[6] << 16) | (static_cast<u32>(b[7]) << 24);
    u8 pcount = b[4] & 0x1F;
    if (!(dsel & 0xFFFC)) a.fault_err(13, 0);
    u32 dtlim = (dsel & 4) ? regs.LDTR.limit : regs.GDTR.limit;
    if (static_cast<u32>(dsel & 0xFFF8) + 7 > dtlim) a.fault_err(13, dsel & 0xFFFC);
    u8 c[8];
    a.descriptor(dsel, c);
    if (!(c[5] & 0x10) || !(c[5] & 0x08)) a.fault_err(13, dsel & 0xFFFC); // target must be code
    u8 ddpl = (c[5] >> 5) & 3;
    bool dconf = (c[5] & 0x04) != 0;
    if (ddpl > cpl) a.fault_err(13, dsel & 0xFFFC); // gate cannot raise privilege
    if (!(c[5] & 0x80)) a.fault_err(11, dsel & 0xFFFC); // target not present
    bool cdb = (c[6] & 0x40) != 0;
    u32 clim = c[0] | (c[1] << 8) | ((c[6] & 0x0F) << 16);
    if (c[6] & 0x80) clim = (clim << 12) | 0xFFF;
    u32 entry = cdb ? doff : (doff & 0xFFFF);
    if (entry > clim) a.fault_err(13, 0);
    if (!dconf && ddpl < cpl) { // inner-ring transfer: new stack from TSS + parameter copy
        if (!is_call) a.fault_err(13, dsel & 0xFFFC); // JMP cannot change privilege
        u8 new_cpl = ddpl;
        u32 new_esp; u16 new_ss;
        SEGD new_ss_cache{};
        u8 new_ss_access{};
        a.prepare();
        load_tss_stack(new_cpl, new_esp, new_ss, new_ss_cache, new_ss_access);
        const bool old_stack32 = segd[SEG_SS].db;
        u32 old_esp = regs.ESP;
        u16 old_ss = regs.SS, old_cs = regs.CS;
        u32 params[32];
        u32 psz = gate32 ? 4 : 2;
        for (u32 i = 0; i < pcount; i++) { // copied preserving memory order, caller top -> callee low
            const u32 stack_off = old_stack32 ? old_esp + i * psz
                                               : (old_esp + i * psz) & 0xFFFFu;
            if (gate32)
                params[i] = old_stack32 ? rd32s(stack_off) : rd32(SEG_SS, stack_off);
            else
                params[i] = old_stack32 ? rd16s(stack_off) : rd16(SEG_SS, stack_off);
        }
        // The target stack load occurs after every source-parameter read. Its Accessed update may
        // fault before the first destination write.
        a.accessed(new_ss, new_ss_access);
        u32 frame_esp = new_esp;
        set_access_cpl(new_cpl);
        if (gate32) {
            a.template push<false>(new_ss_cache, frame_esp, static_cast<u32>(old_ss));
            a.template push<false>(new_ss_cache, frame_esp, old_esp);
        } else {
            a.template push<false>(new_ss_cache, frame_esp, old_ss);
            a.template push<false>(new_ss_cache, frame_esp, static_cast<u16>(old_esp));
        }
        for (i32 i = static_cast<i32>(pcount) - 1; i >= 0; i--) {
            if (gate32) a.template push<false>(new_ss_cache, frame_esp, params[i]);
            else a.template push<false>(new_ss_cache, frame_esp, static_cast<u16>(params[i]));
        }
        if (gate32) {
            a.template push<false>(new_ss_cache, frame_esp, static_cast<u32>(old_cs));
            a.template push<false>(new_ss_cache, frame_esp, ret_off);
        } else {
            a.template push<false>(new_ss_cache, frame_esp, old_cs);
            a.template push<false>(new_ss_cache, frame_esp, static_cast<u16>(ret_off));
        }
        const u16 target_cs = (dsel & 0xFFFC) | new_cpl;
        const SEGD target_cs_cache = descriptor_cache(target_cs, c);
        // CS loads after the copied frame. A failing Accessed update leaves those RAM writes.
        a.accessed(target_cs, c);
        clear_access_cpl();
        regs.SS = new_ss;
        segd[SEG_SS] = new_ss_cache;
        regs.ESP = frame_esp;
        invalidate_stack_cache();
        if (cached_chain_active) cached_chain_host_mmu = false;
        regs.CS = target_cs;
        segd[SEG_CS] = target_cs_cache;
        regs.EIP = entry;
        native_mask_refresh();
        charge_instruction_extra(44 - 4);
        a.charge(86);
        return;
    }
    // same-privilege through the gate: target DPL == CPL, or conforming
    u32 frame_esp = regs.ESP;
    if (is_call) {
        const SEGD stack_cache = segd[SEG_SS];
        if (gate32) {
            a.template push<>(stack_cache, frame_esp, static_cast<u32>(regs.CS));
            a.template push<>(stack_cache, frame_esp, ret_off);
        } else {
            a.template push<>(stack_cache, frame_esp, regs.CS);
            a.template push<>(stack_cache, frame_esp, static_cast<u16>(ret_off));
        }
    }
    const u16 target_cs = (dsel & 0xFFFC) | cpl;
    const SEGD target_cs_cache = descriptor_cache(target_cs, c);
    a.accessed(target_cs, c);
    a.before_commit(target_cs_cache.limit != 0xFFFFFFFFu);
    if (is_call) regs.ESP = frame_esp;
    regs.CS = target_cs;
    segd[SEG_CS] = target_cs_cache;
    regs.EIP = entry;
    native_mask_refresh();
    charge_instruction_extra(is_call ? 22 - 4 : 18 - 3);
    a.charge(is_call ? 52 : 41);
}

template<variants V>
void core<V>::ins_wait(core *cpu) {
    // WAIT/FWAIT exists to be a reporting point for a pending unmasked FPU exception.
    // CR0.MP with CR0.TS makes it #NM first.
    if (traits::isa286 && (cpu->regs.CR0 & 0xAu) == 0xAu) cpu->fault(7);
    if (cpu->fpu.pending()) cpu->fpu_error();
    cpu->d.cyc += 4;
}

template<variants V>
void core<V>::ins_pushf(core *cpu) {
    [[clang::always_inline]] ins_pushf_impl<false>(cpu);
}

template<variants V>
template<bool GuardedFlatHost>
void core<V>::ins_pushf_impl(core *cpu) {
    if (cpu->regs.F.VM && cpu->regs.F.IOPL < 3) cpu->fault(13); // PUSHF/PUSHFD in V86 needs IOPL 3 (no VME) -> #GP(0)
#if defined(PC_CI_RUNTIME_PROFILES)
    if (cpu->flag_profile) [[unlikely]]
        cpu->flag_profile->read(FP_ALL, flag_consumer::materialize);
#endif

    if (cpu->d.osize32)
        cpu->template cached_push32<GuardedFlatHost>((cpu->regs.F.pack() & traits::eflags_mask32) | 0x0002u);
    else
        cpu->template cached_push16<GuardedFlatHost>(cpu->fget16());
    cpu->d.cyc += 10;
}

template<variants V>
void core<V>::ins_popf(core *cpu) {
    [[clang::always_inline]] ins_popf_impl<false>(cpu);
}

template<variants V>
template<bool GuardedFlatHost>
void core<V>::ins_popf_impl(core *cpu) {
    if (cpu->regs.F.VM && cpu->regs.F.IOPL < 3) cpu->fault(13); // POPF/POPFD in V86 needs IOPL 3 (no VME) -> #GP(0)
    u32 v = cpu->d.osize32 ? cpu->template cached_pop32<GuardedFlatHost>()
                      : cpu->template cached_pop16<GuardedFlatHost>();
    // A 16-bit POPF writes only the low word of EFLAGS.
    u32 writable = cpu->d.osize32 ? traits::eflags_mask32 : (traits::eflags_mask32 & 0xFFFFu);
    if (traits::isa386 && (cpu->regs.CR0 & 1)) {
        const u8 level = cpu->cpl();
        if (level != 0) writable &= ~0x00003000u; // only CPL 0 may change IOPL
        if (level > cpu->regs.F.IOPL) writable &= ~0x00000200u; // IF is writable only at CPL <= IOPL
    }
    cpu->regs.F.update(v, writable);
    cpu->native_mask_refresh();
#if defined(PC_CI_RUNTIME_PROFILES)
    if (cpu->flag_profile) [[unlikely]] cpu->flag_profile->overwrite(FP_ALL);
#endif

    // POPF is one of the instructions after which an already-set RF is not automatically
    // cleared. POPFD cannot itself modify RF.
    if (traits::isa386 && cpu->regs.F.RF) cpu->rf_pending_clear = true;
    cpu->d.cyc += 8;
}

template<variants V>
void core<V>::ins_sahf(core *cpu) {
    cpu->fset16((cpu->fget16() & 0xFF00) | cpu->regs.AH);
#if defined(PC_CI_RUNTIME_PROFILES)
    if (cpu->flag_profile) [[unlikely]]
        cpu->flag_profile->overwrite(static_cast<u8>(FP_CF | FP_PF | FP_AF | FP_ZF | FP_SF));
#endif

    cpu->d.cyc += 4;
}

template<variants V>
void core<V>::ins_lahf(core *cpu) {
#if defined(PC_CI_RUNTIME_PROFILES)
    if (cpu->flag_profile) [[unlikely]]
        cpu->flag_profile->read(static_cast<u8>(FP_CF | FP_PF | FP_AF | FP_ZF | FP_SF),
                           flag_consumer::lahf);
#endif

    cpu->regs.AH = cpu->fget16() & 0xFF;
    cpu->d.cyc += 4;
}

// A0-A3
template<variants V>
void core<V>::ins_mov_ax_moffs(core *cpu) {
    [[clang::always_inline]] ins_mov_ax_moffs_impl<false>(cpu);
}

template<variants V>
template<bool AssumeHostMmu>
void core<V>::ins_mov_ax_moffs_impl(core *cpu) {
    u32 off = cpu->d.asize32 ? cpu->immediate32() : cpu->immediate16();
    u32 seg = cpu->data_seg(SEG_DS);
    switch (cpu->d.opcode & 3) {
        case 0: cpu->regs.AL = cpu->template cached_read<u8, AssumeHostMmu, false, AssumeHostMmu>(seg, off); break;
        case 1:
            if (cpu->d.osize32)
                cpu->regs.EAX = cpu->template cached_read<u32, AssumeHostMmu, false, AssumeHostMmu>(seg, off);
            else
                cpu->regs.AX = cpu->template cached_read<u16, AssumeHostMmu, false, AssumeHostMmu>(seg, off);
            break;
        case 2: cpu->template cached_write<u8, AssumeHostMmu, false, AssumeHostMmu>(seg, off, cpu->regs.AL); break;
        case 3:
            if (cpu->d.osize32)
                cpu->template cached_write<u32, AssumeHostMmu, false, AssumeHostMmu>(seg, off, cpu->regs.EAX);
            else
                cpu->template cached_write<u16, AssumeHostMmu, false, AssumeHostMmu>(seg, off, cpu->regs.AX);
            break;
        default: break;
    }
    cpu->d.cyc += 10;
}

#include "opcodes_string.inc"

// A8-A9
template<variants V>
void core<V>::ins_test_a_imm(core *cpu) {
    if (cpu->d.opcode & 1) {
        if (cpu->d.osize32) cpu->alu32(ALU_and, cpu->regs.EAX, cpu->immediate32());
        else cpu->alu16(ALU_and, cpu->regs.AX, cpu->immediate16());
    } else cpu->alu8(ALU_and, cpu->regs.AL, cpu->immediate8());
    cpu->d.cyc += 4;
}

// B0-BF
template<variants V>
void core<V>::ins_mov_r_imm(core *cpu) {
    if (cpu->d.opcode & 8) {
        if (cpu->d.osize32) *cpu->reg32[cpu->d.opcode & 7] = cpu->immediate32();
        else *cpu->reg16[cpu->d.opcode & 7] = cpu->immediate16();
    } else *cpu->reg8[cpu->d.opcode & 7] = cpu->immediate8();
    cpu->d.cyc += 4;
}

// C2-C3 (C0-C1 alias)
template<variants V>
void core<V>::ins_ret_near(core *cpu) {
    [[clang::always_inline]] ins_ret_near_impl<false>(cpu);
}

template<variants V>
template<bool GuardedFlatHost>
void core<V>::ins_ret_near_impl(core *cpu) {
    u16 imm = (cpu->d.opcode & 1) ? 0 : cpu->immediate16();
    const SEGD stack_cache = cpu->segd[SEG_SS];
    u32 stack_esp = cpu->regs.ESP;
    const u32 stack_off = GuardedFlatHost || stack_cache.db
                              ? stack_esp
                              : static_cast<u16>(stack_esp);
    if (cpu->d.osize32) {
        if (traits::word_ffff_gp && cpu->regs.SP >= 0xFFFD) cpu->fault(13);
        const u32 target = GuardedFlatHost
                               ? cpu->template cached_read<u32, true, false, true, true>(SEG_SS, stack_esp)
                               : cpu->template staged_stack_read<u32>(stack_cache, stack_off);
        if (GuardedFlatHost || stack_cache.db) stack_esp += 4;
        else stack_esp = (stack_esp & 0xFFFF0000u) | static_cast<u16>(stack_esp + 4);
        if constexpr (!GuardedFlatHost)
            if (traits::isa386 && target > cpu->segd[SEG_CS].limit) cpu->fault(13);
        if constexpr (GuardedFlatHost) {
            stack_esp += imm;
        } else if (stack_cache.db) {
            stack_esp += imm;
        } else {
            stack_esp = (stack_esp & 0xFFFF0000u) | static_cast<u16>(stack_esp + imm);
        }
        cpu->regs.ESP = stack_esp;
        cpu->regs.EIP = target;
    } else {
        if (traits::word_ffff_gp && cpu->regs.SP == 0xFFFF) cpu->fault(13);
        const u16 target = GuardedFlatHost
                               ? cpu->template cached_read<u16, true, false, true, true>(SEG_SS, stack_esp)
                               : cpu->template staged_stack_read<u16>(stack_cache, stack_off);
        if constexpr (!GuardedFlatHost)
            (void)checked_near_branch_target(cpu, target);
        if (GuardedFlatHost || stack_cache.db) stack_esp += 2;
        else stack_esp = (stack_esp & 0xFFFF0000u) | static_cast<u16>(stack_esp + 2);
        if constexpr (GuardedFlatHost) {
            stack_esp += imm;
        } else if (stack_cache.db) {
            stack_esp += imm;
        } else {
            stack_esp = (stack_esp & 0xFFFF0000u) | static_cast<u16>(stack_esp + imm);
        }
        cpu->regs.ESP = stack_esp;
        cpu->regs.EIP = target;
    }
    cpu->d.cyc += (cpu->d.opcode & 1) ? 16 : 20;
}

// C4 LES / C5 LDS
template<variants V>
void core<V>::ins_les_lds(core *cpu) {
    cpu->fetch_modrm();
    if (cpu->d.ea_is_reg && traits::isa286) cpu->fault(6);
    u16 s;
    u32 value;
    if (cpu->d.osize32) {
        value = cpu->rd32(cpu->d.ea_seg, cpu->d.ea_off);
        s = cpu->rd16(cpu->d.ea_seg, cpu->succ(cpu->d.ea_off, 4));
    } else {
        value = cpu->rd16(cpu->d.ea_seg, cpu->d.ea_off);
        s = cpu->rd16(cpu->d.ea_seg, cpu->succ(cpu->d.ea_off, 2));
    }
    cpu->set_seg(cpu->d.opcode == 0xC4 ? SEG_ES : SEG_DS, s, true);
    if (cpu->d.osize32) *cpu->reg32[(cpu->d.modrm >> 3) & 7] = value;
    else *cpu->reg16[(cpu->d.modrm >> 3) & 7] = static_cast<u16>(value);
    cpu->d.cyc += 16;
}

// C6-C7
template<variants V>
void core<V>::ins_mov_rm_imm(core *cpu) {
    cpu->fetch_modrm();
    if (traits::isa286 && ((cpu->d.modrm >> 3) & 7) != 0) cpu->fault(6);
    if (cpu->d.opcode & 1) {
        if (cpu->d.osize32) cpu->write_rm32(cpu->immediate32());
        else cpu->write_rm16(cpu->immediate16());
    } else cpu->write_rm8(cpu->immediate8());
    cpu->d.cyc += cpu->d.ea_is_reg ? 4 : 10;
}

// CA-CB (C8-C9 alias)
template<variants V>
void core<V>::ins_ret_far(core *cpu) {
    u16 imm = (cpu->d.opcode & 1) ? 0 : cpu->immediate16();
    far_access<-1> a{cpu};
    cpu->ret_far_body(a, imm, (cpu->d.opcode & 1) != 0);
}

template<variants V>
template<i32 FixedOsize>
void core<V>::ret_far_body(far_access<FixedOsize> &a, u16 imm, bool plain) {
    core *cpu = this;
    if (traits::isa386 && (cpu->regs.CR0 & 1) && !cpu->regs.F.VM) { cpu->pm_ret_far_body(a, imm); a.charge(plain ? 26 : 25); return; }
    if constexpr (!traits::isa386) {
        const u16 target = cpu->pop16();
        const u16 target_cs = cpu->pop16();
        cpu->regs.SP += imm;
        cpu->set_seg(SEG_CS, target_cs);
        cpu->regs.IP = target;
        a.charge(plain ? 26 : 25);
        return;
    }
    const SEGD stack_cache = cpu->segd[SEG_SS];
    u32 stack_esp = cpu->regs.ESP;
    const u32 target = a.osize32() ? a.template pop<u32>(stack_cache, stack_esp)
                                 : a.template pop<u16>(stack_cache, stack_esp);
    const u16 target_cs = a.osize32()
                              ? static_cast<u16>(a.template pop<u32>(stack_cache, stack_esp))
                              : a.template pop<u16>(stack_cache, stack_esp);
    SEGD target_cache = cpu->segd[SEG_CS];
    target_cache.base = static_cast<u32>(target_cs) << 4;
    target_cache.wr = true; target_cache.ed = false; target_cache.valid = true;
    target_cache.pl = cpu->regs.F.VM ? 3 : 0;
    if (cpu->regs.F.VM) {
        target_cache.limit = 0xFFFF; target_cache.db = false;
        target_cache.flat = target_cache.flat_write = false;
    } else {
        target_cache.flat = target_cache.base == 0 && target_cache.limit == 0xFFFF'FFFFu;
        target_cache.flat_write = target_cache.flat;
    }
    if (a.osize32() && target > target_cache.limit) a.fault(13);
    if (stack_cache.db) stack_esp += imm;
    else stack_esp = (stack_esp & 0xFFFF0000u) | static_cast<u16>(stack_esp + imm);
    a.before_commit(target_cache.limit != 0xFFFFFFFFu);
    cpu->regs.ESP = stack_esp;
    cpu->regs.CS = target_cs;
    cpu->segd[SEG_CS] = target_cache;
    cpu->regs.EIP = a.osize32() ? target : (target & 0xFFFF);
    cpu->native_mask_refresh();
    a.charge(plain ? 26 : 25);
}

// Protected-mode far RET. Same-privilege returns pop CS:EIP and release `imm` parameter bytes.
// A return to a less-privileged level, target RPL > CPL, additionally restores the caller's
// SS:ESP and releases `imm` bytes from both stacks.
template<variants V>
void core<V>::pm_ret_far(u16 imm) {
    far_access<-1> a{this};
    pm_ret_far_body(a, imm);
}

template<variants V>
template<i32 FixedOsize>
void core<V>::pm_ret_far_body(far_access<FixedOsize> &a, u16 imm) {
    const u8 cpl = this->cpl();
    const SEGD inner_ss_cache = segd[SEG_SS];
    u32 inner_esp = regs.ESP;
    const u32 new_eip = a.osize32() ? a.template pop<u32>(inner_ss_cache, inner_esp)
                                  : a.template pop<u16>(inner_ss_cache, inner_esp);
    const u16 new_cs = a.osize32()
                           ? static_cast<u16>(a.template pop<u32>(inner_ss_cache, inner_esp))
                           : a.template pop<u16>(inner_ss_cache, inner_esp);
    const u8 rpl = new_cs & 3;
    if (!(new_cs & 0xFFFC)) a.fault_err(13, 0);
    u32 tlim = (new_cs & 4) ? regs.LDTR.limit : regs.GDTR.limit;
    if (static_cast<u32>(new_cs & 0xFFF8) + 7 > tlim) a.fault_err(13, new_cs & 0xFFFC);
    u8 b[8];
    a.descriptor(new_cs, b);
    if (!(b[5] & 0x10) || !(b[5] & 0x08)) a.fault_err(13, new_cs & 0xFFFC); // must be code
    if (rpl < cpl) a.fault_err(13, new_cs & 0xFFFC); // cannot return to more privilege
    // as for IRET: a non-conforming segment is entered at exactly its own DPL, a conforming one
    // from any ring at least as privileged as its DPL
    { const u8 dpl = (b[5] >> 5) & 3;
      if ((b[5] & 0x04) ? (dpl > rpl) : (dpl != rpl)) a.fault_err(13, new_cs & 0xFFFC); }
    if (!(b[5] & 0x80)) a.fault_err(11, new_cs & 0xFFFC);
    const SEGD new_cs_cache = descriptor_cache(new_cs, b);
    if ((a.osize32() ? new_eip : (new_eip & 0xFFFFu)) > new_cs_cache.limit) a.fault(13);
    if (rpl > cpl) { // outer return: release inner params, restore caller SS:ESP, release outer params
        if (inner_ss_cache.db) inner_esp += imm;
        else inner_esp = (inner_esp & 0xFFFF0000u) | static_cast<u16>(inner_esp + imm);
        const u32 new_esp = a.osize32() ? a.template pop<u32>(inner_ss_cache, inner_esp)
                                      : a.template pop<u16>(inner_ss_cache, inner_esp);
        const u16 new_ss = a.osize32()
                               ? static_cast<u16>(a.template pop<u32>(inner_ss_cache, inner_esp))
                               : a.template pop<u16>(inner_ss_cache, inner_esp);
        // the restored stack must belong to the ring being returned to and be usable as one
        if (!(new_ss & 0xFFFC)) a.fault_err(13, 0);
        if ((new_ss & 3) != rpl) a.fault_err(13, new_ss & 0xFFFC);
        u8 sb[8]; a.descriptor_checked(new_ss, sb, 13);
        const u8 ss_ar = sb[5];
        if (!(ss_ar & 0x10) || (ss_ar & 0x08) || !(ss_ar & 0x02)) a.fault_err(13, new_ss & 0xFFFC);
        if (((ss_ar >> 5) & 3) != rpl) a.fault_err(13, new_ss & 0xFFFC);
        if (!(ss_ar & 0x80)) a.fault_err(11, new_ss & 0xFFFC);
        const SEGD new_ss_cache = descriptor_cache(new_ss, sb);
        // Accessed-bit writes occur in architectural load order; an earlier one stands if the
        // later one faults, just like earlier frame-memory writes.
        a.accessed(new_cs, b);
        a.accessed(new_ss, sb);
        a.prepare();
        const u8 stale = stale_seg_mask(rpl);
        u32 final_esp = new_esp;
        if (new_ss_cache.db) final_esp += imm;
        else final_esp = (final_esp & 0xFFFF0000u) | static_cast<u16>(final_esp + imm);
        a.before_commit(new_cs_cache.limit != 0xFFFFFFFFu);
        regs.CS = new_cs;
        segd[SEG_CS] = new_cs_cache;
        regs.SS = new_ss;
        segd[SEG_SS] = new_ss_cache;
        regs.ESP = final_esp;
        regs.EIP = a.osize32() ? new_eip : (new_eip & 0xFFFF);
        apply_stale_seg_mask(stale); // caller's data segments unusable at restored outer privilege
        invalidate_stack_cache();
        if (cached_chain_active) cached_chain_host_mmu = false;
        native_mask_refresh();
        charge_instruction_extra(23 - 4);
        return;
    }
    a.accessed(new_cs, b);
    if (inner_ss_cache.db) inner_esp += imm;
    else inner_esp = (inner_esp & 0xFFFF0000u) | static_cast<u16>(inner_esp + imm);
    a.before_commit(new_cs_cache.limit != 0xFFFFFFFFu);
    regs.CS = new_cs;
    segd[SEG_CS] = new_cs_cache;
    regs.ESP = inner_esp;
    regs.EIP = a.osize32() ? new_eip : (new_eip & 0xFFFF);
    native_mask_refresh();
}

template<variants V>
void core<V>::ins_int3(core *cpu) {
    cpu->do_interrupt(3, -1, INT_SOFTWARE_EXCEPTION);
    cpu->d.cyc += 1;
}

// INT1/ICEBP (F1, 386+): a #DB trap without DR6 bits, gate-DPL or V86 IOPL checks.
template<variants V>
void core<V>::ins_int1(core *cpu) {
    cpu->do_interrupt(1, -1, INT_ICEBP);
    cpu->d.cyc += 1;
}

template<variants V>
void core<V>::ins_int_imm(core *cpu) {
    u8 v = cpu->immediate8();

    cpu->do_interrupt(v, -1, true);
    cpu->d.cyc += 0;
}

template<variants V>
void core<V>::ins_into(core *cpu) {
#if defined(PC_CI_RUNTIME_PROFILES)
    if (cpu->flag_profile) [[unlikely]] cpu->flag_profile->read(FP_OF, flag_consumer::into);
#endif

    if (cpu->regs.F.OF) {
        cpu->do_interrupt(4, -1, INT_SOFTWARE_EXCEPTION);
        cpu->charge_instruction_extra(17 - 3);
    }
    else cpu->d.cyc += 4;
}

template<variants V>
void core<V>::ins_iret(core *cpu) {
    far_access<-1> a{cpu};
    cpu->iret_body(a);
}

template<variants V>
template<i32 FixedOsize>
void core<V>::iret_body(far_access<FixedOsize> &a) {
    core *cpu = this;
    if (traits::isa386 && (cpu->regs.CR0 & 1) && cpu->regs.F.VM) { // IRET executed WITHIN V86 mode
        if (cpu->regs.F.IOPL < 3) a.fault(13); // V86 IRET needs IOPL 3, else #GP(0)
        const SEGD stack_cache = cpu->segd[SEG_SS];
        u32 stack_esp = cpu->regs.ESP;
        u32 ip; u16 cs; u32 f;
        if (a.osize32()) {
            ip = a.template pop<u32>(stack_cache, stack_esp);
            cs = static_cast<u16>(a.template pop<u32>(stack_cache, stack_esp));
            f = a.template pop<u32>(stack_cache, stack_esp);
        } else {
            ip = a.template pop<u16>(stack_cache, stack_esp);
            cs = a.template pop<u16>(stack_cache, stack_esp);
            f = a.template pop<u16>(stack_cache, stack_esp);
        }
        FLAGS_t final_flags = cpu->regs.F;
        final_flags.update(f, 0x00004FD5u); // VM/IOPL unchanged
        SEGD cs_cache{static_cast<u32>(cs) << 4, 0xFFFF, false};
        cs_cache.wr = true; cs_cache.valid = true; cs_cache.pl = 3;
        a.before_commit(true);
        cpu->regs.ESP = stack_esp;
        cpu->regs.CS = cs;
        cpu->segd[SEG_CS] = cs_cache;
        cpu->regs.EIP = ip & 0xFFFF;
        cpu->regs.F = final_flags;
        cpu->native_mask_refresh();
#if defined(PC_CI_RUNTIME_PROFILES)
        if (cpu->flag_profile) [[unlikely]] cpu->flag_profile->overwrite(FP_ALL);
#endif

        cpu->rf_pending_clear = cpu->regs.F.RF;
        a.charge(32);
        return;
    }
    if (traits::isa386 && (cpu->regs.CR0 & 1) && cpu->regs.F.NT) { // IRET with NT=1: return to the back-link task
        a.task(0, 2, a.return_pc());
        a.charge(38);
        return;
    }
    if (traits::isa386 && (cpu->regs.CR0 & 1)) { // PM return
        const u8 old_cpl = cpu->cpl();
        const SEGD frame_ss_cache = cpu->segd[SEG_SS];
        u32 frame_esp = cpu->regs.ESP;
        const u32 new_eip = a.osize32() ? a.template pop<u32>(frame_ss_cache, frame_esp)
                                      : a.template pop<u16>(frame_ss_cache, frame_esp);
        const u16 new_cs = a.osize32()
                               ? static_cast<u16>(a.template pop<u32>(frame_ss_cache, frame_esp))
                               : a.template pop<u16>(frame_ss_cache, frame_esp);
        const u32 new_fl = a.osize32() ? a.template pop<u32>(frame_ss_cache, frame_esp)
                                     : a.template pop<u16>(frame_ss_cache, frame_esp);
        if (a.osize32() && old_cpl == 0 && (new_fl & 0x00020000u)) { // IRET into virtual-8086 mode
            const u32 new_esp = a.template pop<u32>(frame_ss_cache, frame_esp);
            const u16 new_ss = static_cast<u16>(a.template pop<u32>(frame_ss_cache, frame_esp));
            const u16 nes = static_cast<u16>(a.template pop<u32>(frame_ss_cache, frame_esp));
            const u16 nds = static_cast<u16>(a.template pop<u32>(frame_ss_cache, frame_esp));
            const u16 nfs = static_cast<u16>(a.template pop<u32>(frame_ss_cache, frame_esp));
            const u16 ngs = static_cast<u16>(a.template pop<u32>(frame_ss_cache, frame_esp));
            const auto v86_cache = [](u16 sel) {
                SEGD cache{static_cast<u32>(sel) << 4, 0xFFFF, false};
                cache.wr = true; cache.valid = true; cache.pl = 3;
                return cache;
            };
            a.before_commit(true);
            cpu->regs.F.unpack(new_fl & (traits::eflags_mask32 | 0x00030000u)); // loads VM + RF + IOPL (from CPL 0)
#if defined(PC_CI_RUNTIME_PROFILES)
            if (cpu->flag_profile) [[unlikely]] cpu->flag_profile->overwrite(FP_ALL);
#endif

            cpu->regs.CS = new_cs; cpu->segd[SEG_CS] = v86_cache(new_cs); cpu->regs.EIP = new_eip & 0xFFFF;
            cpu->regs.SS = new_ss; cpu->segd[SEG_SS] = v86_cache(new_ss); cpu->regs.ESP = new_esp;
            cpu->regs.ES = nes; cpu->segd[SEG_ES] = v86_cache(nes);
            cpu->regs.DS = nds; cpu->segd[SEG_DS] = v86_cache(nds);
            cpu->regs.FS = nfs; cpu->segd[SEG_FS] = v86_cache(nfs);
            cpu->regs.GS = ngs; cpu->segd[SEG_GS] = v86_cache(ngs);
            cpu->rf_pending_clear = cpu->regs.F.RF;
            cpu->invalidate_stack_cache();
            if (cpu->cached_chain_active) cpu->cached_chain_host_mmu = false;
            cpu->native_mask_refresh();
            cpu->charge_instruction_extra(27 - 7);
            a.charge(40);
            return;
        }
        const u8 new_rpl = new_cs & 3;
        // Target CS must be a present executable descriptor. DOS/16M relies on a data selector
        // fault carrying that selector as its mode-switch token.
        if (!(new_cs & 0xFFFC)) a.fault_err(13, 0);
        if (new_rpl < old_cpl) a.fault_err(13, new_cs & 0xFFFC);
        u8 b[8]; a.descriptor_checked(new_cs, b, 13);
        if (!(b[5] & 0x08) || !(b[5] & 0x10)) a.fault_err(13, new_cs & 0xFFFC);
        const u8 cs_dpl = (b[5] >> 5) & 3;
        if ((b[5] & 0x04) ? (cs_dpl > new_rpl) : (cs_dpl != new_rpl))
            a.fault_err(13, new_cs & 0xFFFC);
        if (!(b[5] & 0x80)) a.fault_err(11, new_cs & 0xFFFC);
        const SEGD new_cs_cache = cpu->descriptor_cache(new_cs, b);
        if ((a.osize32() ? new_eip : (new_eip & 0xFFFFu)) > new_cs_cache.limit) a.fault(13);

        u32 final_esp = frame_esp;
        u16 final_ss = cpu->regs.SS;
        SEGD final_ss_cache = cpu->segd[SEG_SS];
        u8 stale = 0;
        if (new_rpl > old_cpl) { // returning outward: restore the outer stack
            final_esp = a.osize32() ? a.template pop<u32>(frame_ss_cache, frame_esp)
                                  : a.template pop<u16>(frame_ss_cache, frame_esp);
            final_ss = a.osize32()
                           ? static_cast<u16>(a.template pop<u32>(frame_ss_cache, frame_esp))
                           : a.template pop<u16>(frame_ss_cache, frame_esp);
            // The restored stack must belong to the ring being returned to and be usable as one.
            // These are #GP, not #TS: the frame came from the interrupted code's stack, not a TSS.
            if (!(final_ss & 0xFFFC)) a.fault_err(13, 0);
            if ((final_ss & 3) != new_rpl) a.fault_err(13, final_ss & 0xFFFC);
            u8 sb[8]; a.descriptor_checked(final_ss, sb, 13);
            const u8 ss_ar = sb[5];
            if (!(ss_ar & 0x10) || (ss_ar & 0x08) || !(ss_ar & 0x02)) a.fault_err(13, final_ss & 0xFFFC);
            if (((ss_ar >> 5) & 3) != new_rpl) a.fault_err(13, final_ss & 0xFFFC);
            if (!(ss_ar & 0x80)) a.fault_err(11, final_ss & 0xFFFC);
            final_ss_cache = cpu->descriptor_cache(final_ss, sb);
            a.accessed(new_cs, b);
            a.accessed(final_ss, sb);
            a.prepare();
            stale = cpu->stale_seg_mask(new_rpl);
        } else {
            a.accessed(new_cs, b);
        }
        // IRET has the same privilege filtering as POPF for IOPL and IF. In particular, a
        // ring-3 IRET cannot clear an IOPL of 3 merely because the word on its stack has those
        // bits clear. Win95's setup VCP does exactly that before executing CLI: losing IOPL here
        // turns the CLI into #GP and sends its DPMI exception reflector into a recursive fault.
        u32 writable = a.osize32() ? (traits::eflags_mask32 | 0x00010000u) : 0x00007FD5u;
        if (old_cpl != 0) writable &= ~0x00003000u;
        if (old_cpl > cpu->regs.F.IOPL) writable &= ~0x00000200u;
        FLAGS_t final_flags = cpu->regs.F;
        final_flags.update(new_fl, writable);
        a.before_commit(new_cs_cache.limit != 0xFFFFFFFFu);
        cpu->regs.CS = new_cs;
        cpu->segd[SEG_CS] = new_cs_cache;
        if (new_rpl > old_cpl) {
            cpu->regs.SS = final_ss;
            cpu->segd[SEG_SS] = final_ss_cache;
            cpu->apply_stale_seg_mask(stale);
            cpu->invalidate_stack_cache();
            if (cpu->cached_chain_active) cpu->cached_chain_host_mmu = false;
        }
        cpu->regs.ESP = final_esp;
        cpu->regs.EIP = a.osize32() ? new_eip : (new_eip & 0xFFFF);
        cpu->regs.F = final_flags;
        cpu->native_mask_refresh();
#if defined(PC_CI_RUNTIME_PROFILES)
        if (cpu->flag_profile) [[unlikely]] cpu->flag_profile->overwrite(FP_ALL);
#endif

        cpu->rf_pending_clear = cpu->regs.F.RF;
        cpu->charge_instruction_extra(new_rpl > old_cpl ? 27 - 7 : 10 - 7);
        a.charge(38);
        return;
    }
    const SEGD stack_cache = cpu->segd[SEG_SS];
    u32 stack_esp = cpu->regs.ESP;
    const u32 new_ip = a.osize32() ? a.template pop<u32>(stack_cache, stack_esp)
                                 : a.template pop<u16>(stack_cache, stack_esp);
    const u16 new_cs = a.osize32()
                           ? static_cast<u16>(a.template pop<u32>(stack_cache, stack_esp))
                           : a.template pop<u16>(stack_cache, stack_esp);
    const u32 new_flags = a.osize32() ? a.template pop<u32>(stack_cache, stack_esp)
                                    : a.template pop<u16>(stack_cache, stack_esp);
    SEGD new_cs_cache = cpu->segd[SEG_CS]; // real-mode load preserves unreal-mode limit/D-bit attrs
    new_cs_cache.base = static_cast<u32>(new_cs) << 4;
    new_cs_cache.wr = true; new_cs_cache.ed = false; new_cs_cache.valid = true; new_cs_cache.pl = 0;
    new_cs_cache.flat = new_cs_cache.base == 0 && new_cs_cache.limit == 0xFFFF'FFFFu;
    new_cs_cache.flat_write = new_cs_cache.flat;
    if (a.osize32() && new_ip > new_cs_cache.limit) a.fault(13);
    FLAGS_t final_flags = cpu->regs.F;
    if (a.osize32()) final_flags.update(new_flags, traits::eflags_mask32);
    else final_flags.setword(static_cast<u16>(new_flags), traits::fmask16, traits::ffixed16);
    a.before_commit(new_cs_cache.limit != 0xFFFFFFFFu);
    cpu->regs.ESP = stack_esp;
    cpu->regs.CS = new_cs;
    cpu->segd[SEG_CS] = new_cs_cache;
    cpu->regs.EIP = a.osize32() ? new_ip : (new_ip & 0xFFFF);
    cpu->regs.F = final_flags;
    cpu->native_mask_refresh();
#if defined(PC_CI_RUNTIME_PROFILES)
    if (cpu->flag_profile) [[unlikely]] cpu->flag_profile->overwrite(FP_ALL);
#endif

    if (traits::isa386) cpu->rf_pending_clear = cpu->regs.F.RF;
    a.charge(32);
}

// D0-D3
template<variants V>
void core<V>::ins_grp2(core *cpu) {
    [[clang::always_inline]] ins_grp2_impl<-1, -1, rm_form::dynamic, -1>(cpu);
}

template<variants V>
template<i32 FixedOpcode, i32 FixedSubop, typename core<V>::rm_form Form, i32 FixedOsize,
         bool AssumeHostMmu>
void core<V>::ins_grp2_impl(core *cpu) {
    cpu->template prepare_modrm<Form>();
    const u32 opcode = FixedOpcode >= 0 ? static_cast<u32>(FixedOpcode) : cpu->d.opcode;
    const u32 sop = FixedSubop >= 0 ? static_cast<u32>(FixedSubop) : (cpu->d.modrm >> 3) & 7;
    u32 count = (opcode & 2) ? cpu->regs.CL : 1;
    if (!traits::shift_count_unmasked) count &= 0x1F;
    const bool osize32 = FixedOsize >= 0 ? FixedOsize != 0 : cpu->d.osize32;
    if (traits::isa286 && count == 0) {
        const bool memory = Form == rm_form::memory ||
                            (Form == rm_form::dynamic && !cpu->d.ea_is_reg);
        if (memory) {
            const auto read_zero = [&]<typename T>() {
#if defined(EMUSYNE_X64_PARA)
                if constexpr (traits::isa686) {
                    auto access = cpu->template resolve_rmw<T, false, AssumeHostMmu, !AssumeHostMmu>(
                        cpu->d.ea_seg, cpu->d.ea_off);
#if defined(PC_CI_ONE_WINDOW)
                    if (access.raw) cpu->commit_rmw(access, access.value);
#else
#endif
                    return;
                }
#endif
                (void)cpu->template cached_read<T, false, false, AssumeHostMmu>(cpu->d.ea_seg, cpu->d.ea_off);
            };
            // P6 follows the hardware write-permission check without writing the destination.
            if (traits::isa386 && (cpu->regs.CR0 & 1) && !cpu->regs.F.VM && !cpu->segd[cpu->d.ea_seg].wr)
                cpu->fault_err(13, 0);
            if (opcode & 1) {
                if (osize32)
                    read_zero.template operator()<u32>();
                else
                    read_zero.template operator()<u16>();
            } else {
                read_zero.template operator()<u8>();
            }
        }
        if constexpr (Form == rm_form::dynamic)
            cpu->d.cyc += cpu->d.ea_is_reg ? 2 : 15;
        else
            cpu->d.cyc += Form == rm_form::reg ? 2 : 15;
        return;
    }
    if (opcode & 1) {
        if (osize32) {
            if constexpr (Form == rm_form::memory) {
                auto destination = cpu->template resolve_rmw<u32, false, AssumeHostMmu>(cpu->d.ea_seg, cpu->d.ea_off);
                const u32 result = cpu->shift32(sop, destination.value, count);
                if (count != 0) cpu->commit_rmw(destination, result);
            } else if constexpr (Form == rm_form::dynamic) {
                if (!cpu->d.ea_is_reg) {
                    auto destination = cpu->template resolve_rmw<u32, false, AssumeHostMmu>(cpu->d.ea_seg, cpu->d.ea_off);
                    const u32 result = cpu->shift32(sop, destination.value, count);
                    if (count != 0) cpu->commit_rmw(destination, result);
                } else {
                    cpu->template write_rm_form<u32, Form, AssumeHostMmu>(
                        cpu->shift32(sop, cpu->template read_rm_form<u32, Form, false, AssumeHostMmu>(), count));
                }
            } else {
                cpu->template write_rm_form<u32, Form, AssumeHostMmu>(
                    cpu->shift32(sop, cpu->template read_rm_form<u32, Form, false, AssumeHostMmu>(), count));
            }
        } else {
            if constexpr (Form == rm_form::memory) {
                auto destination = cpu->template resolve_rmw<u16, false, AssumeHostMmu>(cpu->d.ea_seg, cpu->d.ea_off);
                const u16 result = cpu->shift16(sop, destination.value, count);
                if (!traits::isa286 || count != 0) cpu->commit_rmw(destination, result);
            } else if constexpr (Form == rm_form::dynamic) {
                if (!cpu->d.ea_is_reg) {
                    auto destination = cpu->template resolve_rmw<u16, false, AssumeHostMmu>(cpu->d.ea_seg, cpu->d.ea_off);
                    const u16 result = cpu->shift16(sop, destination.value, count);
                    if (!traits::isa286 || count != 0) cpu->commit_rmw(destination, result);
                } else {
                    cpu->template write_rm_form<u16, Form, AssumeHostMmu>(
                        cpu->shift16(sop, cpu->template read_rm_form<u16, Form, false, AssumeHostMmu>(), count));
                }
            } else {
                cpu->template write_rm_form<u16, Form, AssumeHostMmu>(
                    cpu->shift16(sop, cpu->template read_rm_form<u16, Form, false, AssumeHostMmu>(), count));
            }
        }
    } else if constexpr (Form == rm_form::memory) {
        auto destination = cpu->template resolve_rmw<u8, false, AssumeHostMmu>(cpu->d.ea_seg, cpu->d.ea_off);
        const u8 result = cpu->shift8(sop, destination.value, count);
        if (!traits::isa286 || count != 0) cpu->commit_rmw(destination, result);
    } else if constexpr (Form == rm_form::dynamic) {
        if (!cpu->d.ea_is_reg) {
            auto destination = cpu->template resolve_rmw<u8, false, AssumeHostMmu>(cpu->d.ea_seg, cpu->d.ea_off);
            const u8 result = cpu->shift8(sop, destination.value, count);
            if (!traits::isa286 || count != 0) cpu->commit_rmw(destination, result);
        } else {
            cpu->template write_rm_form<u8, Form, AssumeHostMmu>(
                cpu->shift8(sop, cpu->template read_rm_form<u8, Form, false, AssumeHostMmu>(), count));
        }
    } else {
        cpu->template write_rm_form<u8, Form, AssumeHostMmu>(
            cpu->shift8(sop, cpu->template read_rm_form<u8, Form, false, AssumeHostMmu>(), count));
    }
    if constexpr (Form == rm_form::dynamic)
        cpu->d.cyc += cpu->d.ea_is_reg ? 2 + 4 * count : 15 + 4 * count;
    else
        cpu->d.cyc += Form == rm_form::reg ? 2 + 4 * count : 15 + 4 * count;
}

template<variants V>
void core<V>::ins_aam(core *cpu) {
    u8 div = cpu->immediate8();
    if (div == 0) {
        if (traits::isa386) cpu->fault_keep_flags(0); // #DE keeps the pre-instruction flags
        if (traits::isa286) { // PF tracks !parity(CH) on real silicon
            cpu->regs.F.SF = 0;
            cpu->regs.F.ZF = 0;
            cpu->regs.F.PF = cpu->regs.CH ^ 1u;
            cpu->regs.F.OF = 0;
            cpu->regs.F.AF = 0;
            cpu->regs.F.CF = 0;
            cpu->fault_keep_flags(0);
        }
        cpu->alu8(ALU_cmp, 0, 0); // 808x AAM is CORD-based: INT0 frame carries its initial 0-imm trial sub flags
        cpu->do_interrupt(0);
        return;
    }
    cpu->regs.AH = cpu->regs.AL / div;
    cpu->regs.AL = cpu->regs.AL % div;
    cpu->szp8(cpu->regs.AL);
    cpu->regs.F.CF = 0;
    cpu->regs.F.OF = 0;
    cpu->regs.F.AF = 0;
#if defined(PC_CI_RUNTIME_PROFILES)
    if (cpu->flag_profile) [[unlikely]] cpu->flag_profile->write(FP_ALL, flag_producer::mul_div);
#endif

    cpu->d.cyc += 83;
}

template<variants V>
void core<V>::ins_aad(core *cpu) {
    u8 mul = cpu->immediate8();
    if (traits::isa286) { // real internal ADD: CF/AF/SZP from it, then OF mirrors CF
        cpu->regs.AL = cpu->alu8(ALU_add, cpu->regs.AL, (cpu->regs.AH * mul) & 0xFF);
        cpu->regs.AH = 0;
        cpu->regs.F.OF = cpu->regs.F.CF;
    } else {
        cpu->regs.AL = (cpu->regs.AL + cpu->regs.AH * mul) & 0xFF;
        cpu->regs.AH = 0;
        cpu->szp8(cpu->regs.AL);
        cpu->regs.F.CF = 0;
        cpu->regs.F.OF = 0;
        cpu->regs.F.AF = 0;
#if defined(PC_CI_RUNTIME_PROFILES)
        if (cpu->flag_profile) [[unlikely]] cpu->flag_profile->write(FP_ALL, flag_producer::mul_div);
#endif

    }
    cpu->d.cyc += 60;
}

template<variants V>
void core<V>::ins_salc(core *cpu) {
#if defined(PC_CI_RUNTIME_PROFILES)
    if (cpu->flag_profile) [[unlikely]] cpu->flag_profile->read(FP_CF, flag_consumer::carry);
#endif

    cpu->regs.AL = cpu->regs.F.CF ? 0xFF : 0;
    cpu->d.cyc += 4;
}

template<variants V>
void core<V>::ins_xlat(core *cpu) {
    [[clang::always_inline]] ins_xlat_impl<false>(cpu);
}

template<variants V>
template<bool AssumeHostMmu>
void core<V>::ins_xlat_impl(core *cpu) {
    cpu->regs.AL = cpu->template cached_read<u8, AssumeHostMmu, false, AssumeHostMmu>(
        cpu->data_seg(SEG_DS),
        cpu->d.asize32 ? cpu->regs.EBX + cpu->regs.AL : static_cast<u16>(cpu->regs.BX + cpu->regs.AL));
    cpu->d.cyc += 11;
}

#include "opcodes_x87.inc"

// E0-E2
template<variants V>
void core<V>::ins_loop(core *cpu) {
    i16 disp = static_cast<i16>(sign_extend<8>(cpu->immediate8()));
    const u32 count = cpu->d.asize32 ? cpu->regs.ECX - 1 :
        static_cast<u16>(cpu->regs.CX - 1);
    bool taken = count != 0;
    if (cpu->d.opcode == 0xE0 || cpu->d.opcode == 0xE1) {
#if defined(PC_CI_RUNTIME_PROFILES)
        if (cpu->flag_profile) [[unlikely]] cpu->flag_profile->read(FP_ZF, flag_consumer::loop);
#endif

        if (cpu->d.opcode == 0xE0) taken = taken && !cpu->regs.F.ZF;
        else taken = taken && cpu->regs.F.ZF;
    }
    if (taken) {
        cpu->regs.EIP = checked_near_branch_target(cpu, cpu->regs.EIP + disp);
        cpu->d.cyc += 17;
    } else cpu->d.cyc += 5;
    if (cpu->d.asize32) cpu->regs.ECX = count;
    else cpu->regs.CX = static_cast<u16>(count);
}

template<variants V>
void core<V>::ins_jcxz(core *cpu) {
    i16 disp = static_cast<i16>(sign_extend<8>(cpu->immediate8()));
    if (cpu->d.asize32 ? cpu->regs.ECX == 0 : cpu->regs.CX == 0) {
        cpu->regs.EIP = checked_near_branch_target(cpu, cpu->regs.EIP + disp);
        cpu->d.cyc += 18;
    } else cpu->d.cyc += 6;
}

template<variants V>
void core<V>::ins_in_imm(core *cpu) {
    u8 port = cpu->immediate8();
    if (!cpu->io_permitted(port, (cpu->d.opcode & 1) ? (cpu->d.osize32 ? 4u : 2u) : 1u)) cpu->fault(13);
    const u32 published = cpu->publish_call_out_clock(cpu->executing_cell);
    if (cpu->d.opcode & 1) {
        if (cpu->d.osize32) cpu->regs.EAX = cpu->io_r32(port);
        else cpu->regs.AX = cpu->io_r16(port);
    } else cpu->regs.AL = cpu->io_r8(port);
    cpu->retract_call_out_clock(published);
    cpu->d.cyc += 10;
}

template<variants V>
void core<V>::ins_out_imm(core *cpu) {
    u8 port = cpu->immediate8();
    if (!cpu->io_permitted(port, (cpu->d.opcode & 1) ? (cpu->d.osize32 ? 4u : 2u) : 1u)) cpu->fault(13);
    const u32 published = cpu->publish_call_out_clock(cpu->executing_cell);
    if (cpu->d.opcode & 1) {
        if (cpu->d.osize32) cpu->io_w32(port, cpu->regs.EAX);
        else cpu->io_w16(port, cpu->regs.AX);
    } else cpu->io_w8(port, cpu->regs.AL);
    cpu->retract_call_out_clock(published);
    cpu->d.cyc += 10;
}

template<variants V>
void core<V>::ins_call_near(core *cpu) {
    [[clang::always_inline]] ins_call_near_impl<false>(cpu);
}

template<variants V>
template<bool GuardedFlatHost, bool GuardedEdHost>
void core<V>::ins_call_near_impl(core *cpu) {
    if (cpu->d.osize32) {
        const u32 disp = cpu->immediate32();
        const u32 target = cpu->regs.EIP + disp;
        if constexpr (!(GuardedFlatHost || GuardedEdHost))
            if (traits::isa386 && target > cpu->segd[SEG_CS].limit) cpu->fault(13);
        cpu->template cached_push32<GuardedFlatHost, GuardedEdHost>(
            static_cast<u32>(cpu->d.start_IP) + cpu->d.fetched);
        cpu->regs.EIP = target;
    } else {
        const i16 disp = static_cast<i16>(cpu->immediate16());
        const u32 target = checked_near_branch_target(cpu, cpu->regs.EIP + disp);
        cpu->template cached_push16<GuardedFlatHost>(cpu->regs.IP);
        cpu->regs.EIP = target;
    }
    cpu->d.cyc += 19;
}

template<variants V>
void core<V>::ins_jmp_near(core *cpu) {
    if (cpu->d.osize32) {
        const u32 displacement = cpu->immediate32();
        const u32 target = cpu->regs.EIP + displacement;
        if (traits::isa386 && target > cpu->segd[SEG_CS].limit) cpu->fault(13);
        cpu->regs.EIP = target;
    }
    else {
        const i16 disp = static_cast<i16>(cpu->immediate16());
        cpu->regs.EIP = checked_near_branch_target(cpu, cpu->regs.EIP + disp);
    }
    cpu->d.cyc += 15;
}

template<variants V>
void core<V>::ins_jmp_far(core *cpu) {
    u32 new_off = cpu->d.osize32 ? cpu->immediate32() : cpu->immediate16();
    u16 new_cs = cpu->immediate16();
    cpu->far_transfer(new_cs, new_off, false, static_cast<u32>(cpu->d.start_IP) + cpu->d.fetched);
}

template<variants V>
void core<V>::ins_jmp_short(core *cpu) {
    i16 disp = static_cast<i16>(sign_extend<8>(cpu->immediate8()));
    cpu->regs.EIP = checked_near_branch_target(cpu, cpu->regs.EIP + disp);
    cpu->d.cyc += 15;
}

template<variants V>
void core<V>::ins_in_dx(core *cpu) {
    if (!cpu->io_permitted(cpu->regs.DX, (cpu->d.opcode & 1) ? (cpu->d.osize32 ? 4u : 2u) : 1u)) cpu->fault(13);
    const u32 published = cpu->publish_call_out_clock(cpu->executing_cell);
    if (cpu->d.opcode & 1) {
        if (cpu->d.osize32) cpu->regs.EAX = cpu->io_r32(cpu->regs.DX);
        else cpu->regs.AX = cpu->io_r16(cpu->regs.DX);
    } else cpu->regs.AL = cpu->io_r8(cpu->regs.DX);
    cpu->retract_call_out_clock(published);
    cpu->d.cyc += 8;
}

template<variants V>
void core<V>::ins_out_dx(core *cpu) {
    if (!cpu->io_permitted(cpu->regs.DX, (cpu->d.opcode & 1) ? (cpu->d.osize32 ? 4u : 2u) : 1u)) cpu->fault(13);
    const u32 published = cpu->publish_call_out_clock(cpu->executing_cell);
    if (cpu->d.opcode & 1) {
        if (cpu->d.osize32) cpu->io_w32(cpu->regs.DX, cpu->regs.EAX);
        else cpu->io_w16(cpu->regs.DX, cpu->regs.AX);
    } else cpu->io_w8(cpu->regs.DX, cpu->regs.AL);
    cpu->retract_call_out_clock(published);
    cpu->d.cyc += 8;
}

template<variants V>
void core<V>::ins_hlt(core *cpu) {
    if (traits::isa386 && (cpu->regs.CR0 & 1) && cpu->cpl() != 0) cpu->fault(13); // HLT is CPL-0 only (cpl() = 3 in V86)
    cpu->halted = true;
    cpu->d.cyc += 2;
}

template<variants V>
void core<V>::ins_cmc(core *cpu) {
#if defined(PC_CI_RUNTIME_PROFILES)
    if (cpu->flag_profile) [[unlikely]] {
        cpu->flag_profile->read(FP_CF, flag_consumer::carry);
        cpu->flag_profile->overwrite(FP_CF);
    }
#endif

    cpu->regs.F.CF ^= 1;
    cpu->d.cyc += 2;
}

// 808x microcode division core, CORD: non-restoring bit-loop; flags land from the internal trial
// subtractions, which is what the divide-error interrupt frame captures on real silicon.
template<variants V>
bool core<V>::cord(bool w, u32 a, u32 b, u32 c, u32 &q, u32 &r) {
    const u32 M = w ? 0xFFFF : 0xFF;
    const u32 msb = w ? 0x8000 : 0x80;
    u32 tmpa = a & M, tmpb = b & M, tmpc = c & M;
    if (w) alu16(ALU_cmp, tmpa, tmpb, 0);
    else alu8(ALU_cmp, tmpa, tmpb, 0);
    bool carry = regs.F.CF;
    if (!carry) return false;
    for (u32 n = w ? 16 : 8; n > 0; n--) {
        u32 ci = carry;
        carry = (tmpc & msb) != 0;
        tmpc = ((tmpc << 1) | ci) & M;
        ci = carry;
        carry = (tmpa & msb) != 0;
        tmpa = ((tmpa << 1) | ci) & M;
        if (carry) {
            carry = false;
            tmpa = (tmpa - tmpb) & M;
        } else {
            if (w) alu16(ALU_cmp, tmpa, tmpb, 0);
            else alu8(ALU_cmp, tmpa, tmpb, 0);
            carry = regs.F.CF;
            if (!carry) tmpa = (tmpa - tmpb) & M;
        }
    }
    u32 ci = carry;
    carry = (tmpc & msb) != 0;
    tmpc = ((tmpc << 1) | ci) & M;
    regs.F.CF = (tmpc & msb) != 0;
    q = tmpc;
    r = tmpa;
    return true;
}

// 286 divider: restoring shift-subtract on the register pair; per-iteration compare flags, they
// persist into the #DE frame; a 9th conditional subtract; CF=OF=remainder < divisor, AF=1, SZP
// from the remainder half. 32-bit DIV/IDIV: EDX:EAX / r/m32.
template<variants V>
void core<V>::div386_32(bool sign, u32 divisor) {
    div386_32_impl<false>(sign, divisor, nullptr);
}

template<variants V>
template<bool DirectCell>
void core<V>::div386_32_impl(bool sign, u32 divisor, decoded_cell *cell) {
#if defined(PC_CI_RUNTIME_PROFILES)
    if (ci_division_census_enabled) [[unlikely]]
        div_census_ci[sign ? 5 : 4]++;
#endif

    // #DE delivers the pre-instruction flags; the Intel SDM leaves DIV/IDIV flags undefined.
    const auto divide_error = [&]() __attribute__((always_inline)) {
        if constexpr (DirectCell) prepare_direct_ci_exception(*cell);
        fault_keep_flags(0);
    };
    u64 dividend = (static_cast<u64>(regs.EDX) << 32) | regs.EAX;
    if (divisor == 0) { divide_error(); return; }
    if (!sign) {
        u64 q = dividend / divisor;
        u64 r = dividend % divisor;
        if (q > 0xFFFFFFFFull) { divide_error(); return; }
        regs.EAX = static_cast<u32>(q);
        regs.EDX = static_cast<u32>(r);
    } else {
        i64 sdvd = static_cast<i64>(dividend);
        i32 sdiv = static_cast<i32>(divisor);
        // The x86 quotient overflows, so this is architecturally #DE.
        if (dividend == 0x8000000000000000ull && sdiv == -1) {
            divide_error();
            return;
        }
        i64 q = sdvd / sdiv;
        i64 r = sdvd % sdiv;
        if (q > 2147483647ll || q < -2147483648ll) { divide_error(); return; }
        regs.EAX = static_cast<u32>(q);
        regs.EDX = static_cast<u32>(r);
    }
    regs.F.AF = 1;
#if defined(PC_CI_RUNTIME_PROFILES)
    if (flag_profile) [[unlikely]]
        flag_profile->write(FP_AF, flag_producer::mul_div);
#endif

    if constexpr (!DirectCell) d.cyc += 38;
}

template<variants V>
void core<V>::div286(bool w, bool sign, u32 divisor) {
    div286_impl<false>(w, sign, divisor, nullptr);
}

template<variants V>
template<bool DirectCell>
void core<V>::div286_impl(bool w, bool sign, u32 divisor, decoded_cell *cell) {
#if defined(PC_CI_RUNTIME_PROFILES)
    if (ci_division_census_enabled) [[unlikely]]
        div_census_ci[(w ? 2 : 0) + (sign ? 1 : 0)]++;
#endif

    // The 286's microcode compare flags persist into its #DE frame. From the 386 on, #DE
    // delivers the pre-instruction flags; the SDM leaves them undefined.
    const FLAGS_t entry_flags = regs.F;
    const auto divide_error = [&]() __attribute__((always_inline)) {
        if constexpr (DirectCell) prepare_direct_ci_exception(*cell);
        if constexpr (traits::isa386) regs.F = entry_flags;
        fault_keep_flags(0);
    };
    const u32 HB = w ? 16 : 8;
    const u32 M = w ? 0xFFFFFFFFu : 0xFFFFu;
    const u32 TOP = w ? 0x80000000u : 0x8000u;
    u32 ax = w ? ((static_cast<u32>(regs.DX) << 16) | regs.AX) : regs.AX;
    if (!sign) {
        u32 divhb = divisor << HB;
        bool qov = ax >= divhb;
        bool carry = false;
        for (u32 i = 0; i < HB; i++) {
            if (w) alu16(ALU_cmp, (ax >> 16) & 0xFFFF, divisor, 0);
            else alu8(ALU_cmp, (ax >> 8) & 0xFF, divisor, 0);
            if (ax >= divhb || carry) {
                ax -= divhb;
                ax |= 1;
            }
            carry = (ax & TOP) != 0;
            ax = (ax << 1) & M;
        }
        if (qov) divide_error();
        u32 rem = (ax >> HB) & (w ? 0xFFFF : 0xFF);
        regs.F.CF = regs.F.OF = rem < divisor;
        regs.F.AF = 1;
        if (ax >= divhb || carry) {
            ax -= divhb;
            ax |= 1;
        }
        rem = (ax >> HB) & (w ? 0xFFFF : 0xFF);
        regs.F.PF = static_cast<u8>(rem);
        regs.F.ZF = rem == 0;
        regs.F.SF = (ax & TOP) != 0;
        if (w) {
            regs.AX = ax & 0xFFFF;
            regs.DX = rem;
        } else {
            regs.AL = ax & 0xFF;
            regs.AH = rem;
        }
    } else {
        const u32 HM = w ? 0xFFFF : 0xFF;
        bool ndv = (divisor & (TOP >> HB ? 0 : 0)) != 0;
        ndv = (divisor & (w ? 0x8000u : 0x80u)) != 0;
        bool ndd = (ax & TOP) != 0;
        u32 odv = divisor;
        if (ndv) divisor = (0 - divisor) & HM;
        if (ndd) ax = ~ax & M;
        u32 divhb1 = (divisor << HB) - 1;
        bool qov = ax >= (divisor << (HB - 1));
        if constexpr (traits::isa686) {
            // The microcode loop uses a one's-complement negative dividend. Positive quotients
            // must be < SBIT, negative magnitudes < SBIT+1.
            const u32 magnitude = ax + static_cast<u32>(ndd);
            const u32 limit = (divisor << (HB - 1)) + (ndd != ndv ? divisor : 0);
            qov = magnitude >= limit;
        }
        for (u32 i = 0; i < HB; i++) {
            ax = (ax << 1) & M;
            if (ax > divhb1) ax -= divhb1;
        }
        u32 q = ax & HM;
        u32 rem = (ax >> HB) & HM;
        regs.F.AF = 1;
        u32 rb = (ndd ? ~rem : rem) & HM;
        regs.F.PF = static_cast<u8>(rb);
        regs.F.ZF = rb == 0;
        regs.F.SF = (rb & (TOP >> HB)) != 0;
        u32 rb2 = (ndv ? ~rem : rem) & HM;
        regs.F.CF = regs.F.OF = rb2 < odv;
        if (ndd) rem = (rem + 1) & HM;
        if (rem == divisor) {
            rem = 0;
            q = (q + 1) & HM;
            regs.F.PF = 0;
            regs.F.ZF = 1;
            regs.F.SF = 0;
        }
        if (ndd) rem = (0 - rem) & HM;
        if (ndd != ndv) {
            q = (0 - q) & HM;
            if constexpr (!traits::isa686)
                if (q == (TOP >> HB)) qov = false;
        }
        if (qov) divide_error();
        if (w) {
            regs.AX = q;
            regs.DX = rem;
        } else {
            regs.AL = q & 0xFF;
            regs.AH = rem & 0xFF;
        }
    }
#if defined(PC_CI_RUNTIME_PROFILES)
    if (flag_profile) [[unlikely]]
        flag_profile->write(FP_ALL, flag_producer::mul_div);
#endif

    if constexpr (!DirectCell) d.cyc += w ? 22 : 14;
}

// F6-F7 /6 /7: DIV and IDIV via CORD, PREIDIV/POSTIDIV sign handling, NEGATE co-routine.
// A REP prefix on IDIV negates the quotient, 808x quirk.
template<variants V>
void core<V>::div_grp3(bool w, bool sign, u32 divisor) {
    const u32 M = w ? 0xFFFF : 0xFF;
    const u32 msb = w ? 0x8000 : 0x80;
    u32 hi = w ? regs.DX : regs.AH;
    u32 lo = w ? regs.AX : regs.AL;
    bool negate = sign && d.rep != 0;
    u32 tmpa = hi, tmpb = divisor, tmpc = lo;
    if (sign) {
        if (tmpa & msb) { // NEGATE the 2x-width dividend: low negated, high complemented on borrow
            bool borrow = tmpc != 0;
            tmpc = (0 - tmpc) & M;
            tmpa = borrow ? (~tmpa & M) : ((0 - tmpa) & M);
            negate = !negate;
        }
        bool bneg = (tmpb & msb) != 0;
        regs.F.CF = bneg;
        if (bneg) {
            tmpb = (0 - tmpb) & M;
            negate = !negate;
        }
    }
    u32 q, r;
    if (!cord(w, tmpa, tmpb, tmpc, q, r)) {
        if (traits::isa286) fault(0);
        do_interrupt(0);
        return;
    }
    if (sign) {
        if (!regs.F.CF) { // POSTIDIV signed-overflow check on CORD's final carry
            if (traits::isa286) fault(0);
            do_interrupt(0);
            return;
        }
        if (hi & msb) r = (0 - r) & M;
        q = negate ? (q + 1) & M : ~q & M;
        regs.F.CF = 0;
        regs.F.OF = 0;
    } else q = ~q & M;
    if (w) {
        regs.AX = q & 0xFFFF;
        regs.DX = r & 0xFFFF;
    } else {
        regs.AL = q & 0xFF;
        regs.AH = r & 0xFF;
    }
    if (traits::isa286) {
        if (w) szp16(r & 0xFFFF);
        else szp8(r & 0xFF);
        regs.F.AF = 1;
        regs.F.OF = regs.F.CF;
    }
#if defined(PC_CI_RUNTIME_PROFILES)
    if (flag_profile) [[unlikely]]
        flag_profile->write(FP_ALL, flag_producer::mul_div);
#endif

    d.cyc += w ? 155 : 85;
}

// F6-F7
template<variants V>
void core<V>::ins_grp3(core *cpu) {
    [[clang::always_inline]] ins_grp3_impl<-1, -1, rm_form::dynamic, -1>(cpu);
}

template<variants V>
template<i32 FixedOpcode, i32 FixedSubop, typename core<V>::rm_form Form, i32 FixedOsize,
         bool AssumeHostMmu>
void core<V>::ins_grp3_impl(core *cpu) {
    cpu->template prepare_modrm<Form>();
    const u32 opcode = FixedOpcode >= 0 ? static_cast<u32>(FixedOpcode) : cpu->d.opcode;
    const u32 sub = FixedSubop >= 0 ? static_cast<u32>(FixedSubop) : (cpu->d.modrm >> 3) & 7;
    const bool w = opcode & 1;
    const bool osize32 = FixedOsize >= 0 ? FixedOsize != 0 : cpu->d.osize32;
    const bool w32 = w && osize32;
    const bool rm_is_reg = Form == rm_form::reg ||
                           (Form == rm_form::dynamic && cpu->d.ea_is_reg);
    switch (sub) {
        case 0:
        case 1: { // TEST imm
            // The explicit immediate is part of the instruction stream and must be acquired
            // before the data operand.
            if (w32) {
                const u32 imm = cpu->immediate32();
                cpu->alu32(ALU_and, cpu->template read_rm_form<u32, Form, false, AssumeHostMmu>(), imm);
            } else if (w) {
                const u16 imm = cpu->immediate16();
                cpu->alu16(ALU_and, cpu->template read_rm_form<u16, Form, false, AssumeHostMmu>(), imm);
            } else {
                const u8 imm = cpu->immediate8();
                cpu->alu8(ALU_and, cpu->template read_rm_form<u8, Form, false, AssumeHostMmu>(), imm);
            }
            cpu->d.cyc += rm_is_reg ? 5 : 11;
            break;
        }
        case 2: // NOT
            if constexpr (Form == rm_form::memory) {
                if (w32) {
                    auto access = cpu->template resolve_rmw<u32, false, AssumeHostMmu>(cpu->d.ea_seg, cpu->d.ea_off);
                    cpu->commit_rmw(access, ~access.value);
                } else if (w) {
                    auto access = cpu->template resolve_rmw<u16, false, AssumeHostMmu>(cpu->d.ea_seg, cpu->d.ea_off);
                    cpu->commit_rmw(access, static_cast<u16>(~access.value));
                } else {
                    auto access = cpu->template resolve_rmw<u8, false, AssumeHostMmu>(cpu->d.ea_seg, cpu->d.ea_off);
                    cpu->commit_rmw(access, static_cast<u8>(~access.value));
                }
            } else if (w32) {
                cpu->template write_rm_form<u32, Form, AssumeHostMmu>(
                    ~cpu->template read_rm_form<u32, Form, false, AssumeHostMmu>());
            } else if (w) {
                cpu->template write_rm_form<u16, Form, AssumeHostMmu>(static_cast<u16>(
                    ~cpu->template read_rm_form<u16, Form, false, AssumeHostMmu>()));
            } else {
                cpu->template write_rm_form<u8, Form, AssumeHostMmu>(static_cast<u8>(
                    ~cpu->template read_rm_form<u8, Form, false, AssumeHostMmu>()));
            }
            cpu->d.cyc += rm_is_reg ? 3 : 16;
            break;
        case 3: // NEG
            if constexpr (Form == rm_form::memory) {
                if (w32) {
                    auto access = cpu->template resolve_rmw<u32, false, AssumeHostMmu>(cpu->d.ea_seg, cpu->d.ea_off);
                    const auto result = cpu->template calculate_alu<u32>(
                        ALU_sub, 0, access.value);
                    cpu->commit_rmw(access, result.value);
                    cpu->commit_alu(result, ALU_sub);
                } else if (w) {
                    auto access = cpu->template resolve_rmw<u16, false, AssumeHostMmu>(cpu->d.ea_seg, cpu->d.ea_off);
                    const auto result = cpu->template calculate_alu<u16>(
                        ALU_sub, 0, access.value);
                    cpu->commit_rmw(access, result.value);
                    cpu->commit_alu(result, ALU_sub);
                } else {
                    auto access = cpu->template resolve_rmw<u8, false, AssumeHostMmu>(cpu->d.ea_seg, cpu->d.ea_off);
                    const auto result = cpu->template calculate_alu<u8>(
                        ALU_sub, 0, access.value);
                    cpu->commit_rmw(access, result.value);
                    cpu->commit_alu(result, ALU_sub);
                }
            } else if constexpr (Form == rm_form::dynamic) {
                if (!cpu->d.ea_is_reg) {
                    if (w32) {
                        auto access = cpu->template resolve_rmw<u32, false, AssumeHostMmu>(cpu->d.ea_seg, cpu->d.ea_off);
                        const auto result = cpu->template calculate_alu<u32>(ALU_sub, 0, access.value);
                        cpu->commit_rmw(access, result.value);
                        cpu->commit_alu(result, ALU_sub);
                    } else if (w) {
                        auto access = cpu->template resolve_rmw<u16, false, AssumeHostMmu>(cpu->d.ea_seg, cpu->d.ea_off);
                        const auto result = cpu->template calculate_alu<u16>(ALU_sub, 0, access.value);
                        cpu->commit_rmw(access, result.value);
                        cpu->commit_alu(result, ALU_sub);
                    } else {
                        auto access = cpu->template resolve_rmw<u8, false, AssumeHostMmu>(cpu->d.ea_seg, cpu->d.ea_off);
                        const auto result = cpu->template calculate_alu<u8>(ALU_sub, 0, access.value);
                        cpu->commit_rmw(access, result.value);
                        cpu->commit_alu(result, ALU_sub);
                    }
                } else if (w32) {
                    cpu->template write_rm_form<u32, Form, AssumeHostMmu>(cpu->alu32(
                        ALU_sub, 0, cpu->template read_rm_form<u32, Form, false, AssumeHostMmu>()));
                } else if (w) {
                    cpu->template write_rm_form<u16, Form, AssumeHostMmu>(cpu->alu16(
                        ALU_sub, 0, cpu->template read_rm_form<u16, Form, false, AssumeHostMmu>()));
                } else {
                    cpu->template write_rm_form<u8, Form, AssumeHostMmu>(cpu->alu8(
                        ALU_sub, 0, cpu->template read_rm_form<u8, Form, false, AssumeHostMmu>()));
                }
            } else if (w32) {
                cpu->template write_rm_form<u32, Form, AssumeHostMmu>(cpu->alu32(
                    ALU_sub, 0, cpu->template read_rm_form<u32, Form, false, AssumeHostMmu>()));
            } else if (w) {
                cpu->template write_rm_form<u16, Form, AssumeHostMmu>(cpu->alu16(
                    ALU_sub, 0, cpu->template read_rm_form<u16, Form, false, AssumeHostMmu>()));
            } else {
                cpu->template write_rm_form<u8, Form, AssumeHostMmu>(cpu->alu8(
                    ALU_sub, 0, cpu->template read_rm_form<u8, Form, false, AssumeHostMmu>()));
            }
            cpu->d.cyc += rm_is_reg ? 3 : 16;
            break;
        case 4: // MUL. CF=OF = high half nonzero; P6 preserves undefined SZPA.
            if (w32) {
                u64 r = static_cast<u64>(cpu->regs.EAX) *
                        cpu->template read_rm_form<u32, Form, false, AssumeHostMmu>();
                cpu->regs.EAX = r & 0xFFFFFFFFu;
                cpu->regs.EDX = r >> 32;
                cpu->regs.F.CF = cpu->regs.F.OF = cpu->regs.EDX != 0;
                if constexpr (!traits::isa686) {
                    cpu->szp32(cpu->regs.EDX);
                    cpu->regs.F.AF = 1;
                }
            } else if (w) {
                u32 r = static_cast<u32>(cpu->regs.AX) *
                        cpu->template read_rm_form<u16, Form, false, AssumeHostMmu>();
                cpu->regs.AX = r & 0xFFFF;
                cpu->regs.DX = r >> 16;
                cpu->regs.F.CF = cpu->regs.F.OF = cpu->regs.DX != 0;
                if constexpr (!traits::isa686) {
                    cpu->szp16(traits::isa286 ? cpu->regs.DX : cpu->regs.AX);
                    if constexpr (traits::isa286) cpu->regs.F.AF = 1;
                }
            } else {
                u16 r = static_cast<u16>(cpu->regs.AL) *
                        cpu->template read_rm_form<u8, Form, false, AssumeHostMmu>();
                cpu->regs.AX = r;
                cpu->regs.F.CF = cpu->regs.F.OF = cpu->regs.AH != 0;
                if constexpr (!traits::isa686) {
                    cpu->szp8(traits::isa286 ? cpu->regs.AH : cpu->regs.AL);
                    if constexpr (traits::isa286) cpu->regs.F.AF = 1;
                }
            }
#if defined(PC_CI_RUNTIME_PROFILES)
            if (cpu->flag_profile) [[unlikely]]
                cpu->flag_profile->write(traits::isa686 ? FP_CF | FP_OF : FP_ALL, flag_producer::mul_div);
#endif

            cpu->d.cyc += w ? 118 : 70;
            break;
        case 5: // IMUL. CF=OF = signed overflow; P6 preserves undefined SZPA.
            if (w32) {
                i64 r = static_cast<i64>(static_cast<i32>(cpu->regs.EAX)) *
                        static_cast<i32>(cpu->template read_rm_form<u32, Form, false, AssumeHostMmu>());
                cpu->regs.EAX = r & 0xFFFFFFFFu;
                cpu->regs.EDX = (r >> 32) & 0xFFFFFFFFu;
                cpu->regs.F.CF = cpu->regs.F.OF = r != static_cast<i64>(static_cast<i32>(cpu->regs.EAX));
                if constexpr (!traits::isa686) {
                    cpu->szp32(cpu->regs.EDX);
                    cpu->regs.F.AF = 1;
                }
            } else if (w) {
                i32 r = static_cast<i32>(static_cast<i16>(cpu->regs.AX)) *
                        static_cast<i16>(cpu->template read_rm_form<u16, Form, false, AssumeHostMmu>());
                cpu->regs.AX = r & 0xFFFF;
                cpu->regs.DX = (r >> 16) & 0xFFFF;
                cpu->regs.F.CF = cpu->regs.F.OF = r != static_cast<i32>(static_cast<i16>(cpu->regs.AX));
                if constexpr (!traits::isa686) {
                    cpu->szp16(traits::isa286 ? cpu->regs.DX : cpu->regs.AX);
                    if constexpr (traits::isa286) cpu->regs.F.AF = 1;
                }
            } else {
                i16 r = static_cast<i16>(static_cast<i8>(cpu->regs.AL)) *
                        static_cast<i8>(cpu->template read_rm_form<u8, Form, false, AssumeHostMmu>());
                cpu->regs.AX = static_cast<u16>(r);
                cpu->regs.F.CF = cpu->regs.F.OF = r != static_cast<i16>(static_cast<i8>(cpu->regs.AL));
                if constexpr (!traits::isa686) {
                    cpu->szp8(traits::isa286 ? cpu->regs.AH : cpu->regs.AL);
                    if constexpr (traits::isa286) cpu->regs.F.AF = 1;
                }
            }
#if defined(PC_CI_RUNTIME_PROFILES)
            if (cpu->flag_profile) [[unlikely]]
                cpu->flag_profile->write(traits::isa686 ? FP_CF | FP_OF : FP_ALL, flag_producer::mul_div);
#endif

            cpu->d.cyc += w ? 128 : 80;
            break;
        case 6: // DIV
            if (w32) cpu->div386_32(false, cpu->template read_rm_form<u32, Form, false, AssumeHostMmu>());
            else if (traits::isa286)
                cpu->div286(w, false, w ? cpu->template read_rm_form<u16, Form, false, AssumeHostMmu>()
                                   : cpu->template read_rm_form<u8, Form, false, AssumeHostMmu>());
            else
                cpu->div_grp3(w, false, w ? cpu->template read_rm_form<u16, Form, false, AssumeHostMmu>()
                                     : cpu->template read_rm_form<u8, Form, false, AssumeHostMmu>());
            break;
        case 7: // IDIV
            if (w32) cpu->div386_32(true, cpu->template read_rm_form<u32, Form, false, AssumeHostMmu>());
            else if (traits::isa286)
                cpu->div286(w, true, w ? cpu->template read_rm_form<u16, Form, false, AssumeHostMmu>()
                                  : cpu->template read_rm_form<u8, Form, false, AssumeHostMmu>());
            else
                cpu->div_grp3(w, true, w ? cpu->template read_rm_form<u16, Form, false, AssumeHostMmu>()
                                    : cpu->template read_rm_form<u8, Form, false, AssumeHostMmu>());
            break;
        default: break;
    }
}

// F5, F8-FD
template<variants V>
void core<V>::ins_flagop(core *cpu) {
    [[clang::always_inline]] ins_flagop_impl<-1>(cpu);
}

template<variants V>
template<i32 FixedOpcode>
void core<V>::ins_flagop_impl(core *cpu) {
    const u32 opcode = FixedOpcode >= 0 ? static_cast<u32>(FixedOpcode) : cpu->d.opcode;
    switch (opcode) {
        case 0xF8:
            cpu->regs.F.CF = 0;
#if defined(PC_CI_RUNTIME_PROFILES)
            if (cpu->flag_profile) [[unlikely]] cpu->flag_profile->overwrite(FP_CF);
#endif

            break;
        case 0xF9:
            cpu->regs.F.CF = 1;
#if defined(PC_CI_RUNTIME_PROFILES)
            if (cpu->flag_profile) [[unlikely]] cpu->flag_profile->overwrite(FP_CF);
#endif

            break;
        case 0xFA: if (!cpu->iopl_ok()) cpu->fault(13); cpu->regs.F.IF = 0; break; // CLI
        case 0xFB:
            if (!cpu->iopl_ok()) cpu->fault(13);
            cpu->regs.F.IF = 1;
            cpu->interrupt_inhibit = true;
            break; // STI
        case 0xFC: cpu->regs.F.DF = 0; break;
        case 0xFD: cpu->regs.F.DF = 1; break;
        default: break;
    }
    cpu->d.cyc += 2;
}

// FE
template<variants V>
void core<V>::ins_grp4(core *cpu) {
    [[clang::always_inline]] ins_grp4_impl<-1, rm_form::dynamic>(cpu);
}

template<variants V>
template<i32 FixedSubop, typename core<V>::rm_form Form, bool AssumeHostMmu>
void core<V>::ins_grp4_impl(core *cpu) {
    cpu->template prepare_modrm<Form>();
    const u32 sub = FixedSubop >= 0 ? static_cast<u32>(FixedSubop) : (cpu->d.modrm >> 3) & 7;
    // Group 4 defines only /0 INC and /1 DEC; 286+ raise #UD for /2-/7. The 808x aliases the
    // remaining rows onto INC/DEC.
    if (traits::isa286 && sub >= 2) cpu->fault(6);
    u8 cf = cpu->regs.F.CF;
    const u32 alu_op = sub == 1 ? ALU_sub : ALU_add;
    if constexpr (Form == rm_form::memory) {
        auto destination = cpu->template resolve_rmw<u8, false, AssumeHostMmu>(cpu->d.ea_seg, cpu->d.ea_off);
        const auto result = cpu->template calculate_alu<u8>(
            alu_op, destination.value, 1);
        cpu->commit_rmw(destination, result.value);
        cpu->commit_alu(result, alu_op, 0);
    } else if constexpr (Form == rm_form::dynamic) {
        if (!cpu->d.ea_is_reg) {
            auto destination = cpu->template resolve_rmw<u8, false, AssumeHostMmu>(cpu->d.ea_seg, cpu->d.ea_off);
            const auto result = cpu->template calculate_alu<u8>(
                alu_op, destination.value, 1);
            cpu->commit_rmw(destination, result.value);
            cpu->commit_alu(result, alu_op, 0);
        } else {
            cpu->template write_rm_form<u8, Form, AssumeHostMmu>(cpu->alu8(
                alu_op, cpu->template read_rm_form<u8, Form, false, AssumeHostMmu>(), 1, 0));
        }
    } else {
        cpu->template write_rm_form<u8, Form, AssumeHostMmu>(cpu->alu8(
            alu_op, cpu->template read_rm_form<u8, Form, false, AssumeHostMmu>(), 1, 0));
    }
    cpu->regs.F.CF = cf;
#if defined(PC_CI_RUNTIME_PROFILES)
    if (cpu->flag_profile) [[unlikely]]
        cpu->flag_profile->write(static_cast<u8>(FP_ALL & ~FP_CF), flag_producer::inc_dec);
#endif

    if constexpr (Form == rm_form::dynamic) cpu->d.cyc += cpu->d.ea_is_reg ? 3 : 15;
    else cpu->d.cyc += Form == rm_form::reg ? 3 : 15;
}

// FF
template<variants V>
void core<V>::ins_grp5(core *cpu) {
    [[clang::always_inline]] ins_grp5_impl<-1, rm_form::dynamic, -1>(cpu);
}

template<variants V>
template<i32 FixedSubop, typename core<V>::rm_form Form, i32 FixedOsize, bool AssumeHostMmu,
         bool GuardedEdStack>
void core<V>::ins_grp5_impl(core *cpu) {
    cpu->template prepare_modrm<Form>();
    const u32 sub = FixedSubop >= 0 ? static_cast<u32>(FixedSubop) : (cpu->d.modrm >> 3) & 7;
    const bool osize32 = FixedOsize >= 0 ? FixedOsize != 0 : cpu->d.osize32;
    switch (sub) {
        case 0: { // INC r/m
            u8 cf = cpu->regs.F.CF;
            if (osize32) {
                if constexpr (Form == rm_form::memory) {
                    auto destination = cpu->template resolve_rmw<u32, false, AssumeHostMmu>(cpu->d.ea_seg, cpu->d.ea_off);
                    const auto result = cpu->template calculate_alu<u32>(
                        ALU_add, destination.value, 1);
                    cpu->commit_rmw(destination, result.value);
                    cpu->commit_alu(result, ALU_add, 0);
                } else if constexpr (Form == rm_form::dynamic) {
                    if (!cpu->d.ea_is_reg) {
                        auto destination = cpu->template resolve_rmw<u32, false, AssumeHostMmu>(cpu->d.ea_seg, cpu->d.ea_off);
                        const auto result = cpu->template calculate_alu<u32>(
                            ALU_add, destination.value, 1);
                        cpu->commit_rmw(destination, result.value);
                        cpu->commit_alu(result, ALU_add, 0);
                    } else {
                        cpu->template write_rm_form<u32, Form, AssumeHostMmu>(cpu->alu32(
                            ALU_add, cpu->template read_rm_form<u32, Form, false, AssumeHostMmu>(), 1, 0));
                    }
                } else {
                    cpu->template write_rm_form<u32, Form, AssumeHostMmu>(cpu->alu32(
                        ALU_add, cpu->template read_rm_form<u32, Form, false, AssumeHostMmu>(), 1, 0));
                }
            } else if constexpr (Form == rm_form::memory) {
                auto destination = cpu->template resolve_rmw<u16, false, AssumeHostMmu>(cpu->d.ea_seg, cpu->d.ea_off);
                const auto result = cpu->template calculate_alu<u16>(
                    ALU_add, destination.value, 1);
                cpu->commit_rmw(destination, result.value);
                cpu->commit_alu(result, ALU_add, 0);
            } else if constexpr (Form == rm_form::dynamic) {
                if (!cpu->d.ea_is_reg) {
                    auto destination = cpu->template resolve_rmw<u16, false, AssumeHostMmu>(cpu->d.ea_seg, cpu->d.ea_off);
                    const auto result = cpu->template calculate_alu<u16>(
                        ALU_add, destination.value, 1);
                    cpu->commit_rmw(destination, result.value);
                    cpu->commit_alu(result, ALU_add, 0);
                } else {
                    cpu->template write_rm_form<u16, Form, AssumeHostMmu>(cpu->alu16(
                        ALU_add, cpu->template read_rm_form<u16, Form, false, AssumeHostMmu>(), 1, 0));
                }
            } else {
                cpu->template write_rm_form<u16, Form, AssumeHostMmu>(cpu->alu16(
                    ALU_add, cpu->template read_rm_form<u16, Form, false, AssumeHostMmu>(), 1, 0));
            }
            cpu->regs.F.CF = cf;
#if defined(PC_CI_RUNTIME_PROFILES)
            if (cpu->flag_profile) [[unlikely]]
                cpu->flag_profile->write(static_cast<u8>(FP_ALL & ~FP_CF), flag_producer::inc_dec);
#endif

            if constexpr (Form == rm_form::dynamic) cpu->d.cyc += cpu->d.ea_is_reg ? 3 : 15;
            else cpu->d.cyc += Form == rm_form::reg ? 3 : 15;
            break;
        }
        case 1: { // DEC r/m
            u8 cf = cpu->regs.F.CF;
            if (osize32) {
                if constexpr (Form == rm_form::memory) {
                    auto destination = cpu->template resolve_rmw<u32, false, AssumeHostMmu>(cpu->d.ea_seg, cpu->d.ea_off);
                    const auto result = cpu->template calculate_alu<u32>(
                        ALU_sub, destination.value, 1);
                    cpu->commit_rmw(destination, result.value);
                    cpu->commit_alu(result, ALU_sub, 0);
                } else if constexpr (Form == rm_form::dynamic) {
                    if (!cpu->d.ea_is_reg) {
                        auto destination = cpu->template resolve_rmw<u32, false, AssumeHostMmu>(cpu->d.ea_seg, cpu->d.ea_off);
                        const auto result = cpu->template calculate_alu<u32>(
                            ALU_sub, destination.value, 1);
                        cpu->commit_rmw(destination, result.value);
                        cpu->commit_alu(result, ALU_sub, 0);
                    } else {
                        cpu->template write_rm_form<u32, Form, AssumeHostMmu>(cpu->alu32(
                            ALU_sub, cpu->template read_rm_form<u32, Form, false, AssumeHostMmu>(), 1, 0));
                    }
                } else {
                    cpu->template write_rm_form<u32, Form, AssumeHostMmu>(cpu->alu32(
                        ALU_sub, cpu->template read_rm_form<u32, Form, false, AssumeHostMmu>(), 1, 0));
                }
            } else if constexpr (Form == rm_form::memory) {
                auto destination = cpu->template resolve_rmw<u16, false, AssumeHostMmu>(cpu->d.ea_seg, cpu->d.ea_off);
                const auto result = cpu->template calculate_alu<u16>(
                    ALU_sub, destination.value, 1);
                cpu->commit_rmw(destination, result.value);
                cpu->commit_alu(result, ALU_sub, 0);
            } else if constexpr (Form == rm_form::dynamic) {
                if (!cpu->d.ea_is_reg) {
                    auto destination = cpu->template resolve_rmw<u16, false, AssumeHostMmu>(cpu->d.ea_seg, cpu->d.ea_off);
                    const auto result = cpu->template calculate_alu<u16>(
                        ALU_sub, destination.value, 1);
                    cpu->commit_rmw(destination, result.value);
                    cpu->commit_alu(result, ALU_sub, 0);
                } else {
                    cpu->template write_rm_form<u16, Form, AssumeHostMmu>(cpu->alu16(
                        ALU_sub, cpu->template read_rm_form<u16, Form, false, AssumeHostMmu>(), 1, 0));
                }
            } else {
                cpu->template write_rm_form<u16, Form, AssumeHostMmu>(cpu->alu16(
                    ALU_sub, cpu->template read_rm_form<u16, Form, false, AssumeHostMmu>(), 1, 0));
            }
            cpu->regs.F.CF = cf;
#if defined(PC_CI_RUNTIME_PROFILES)
            if (cpu->flag_profile) [[unlikely]]
                cpu->flag_profile->write(static_cast<u8>(FP_ALL & ~FP_CF), flag_producer::inc_dec);
#endif

            if constexpr (Form == rm_form::dynamic) cpu->d.cyc += cpu->d.ea_is_reg ? 3 : 15;
            else cpu->d.cyc += Form == rm_form::reg ? 3 : 15;
            break;
        }
        case 2: { // CALL near indirect: operand read before the push, "call sp" targets old SP
            if (osize32) {
                const u32 target = cpu->template read_rm_form<u32, Form, AssumeHostMmu, AssumeHostMmu>();
                if constexpr (!(AssumeHostMmu || GuardedEdStack))
                    if (traits::isa386 && target > cpu->segd[SEG_CS].limit) cpu->fault(13);
                cpu->template cached_push32<AssumeHostMmu && !GuardedEdStack, GuardedEdStack>(cpu->regs.EIP);
                cpu->regs.EIP = target;
                if constexpr (Form == rm_form::dynamic) cpu->d.cyc += cpu->d.ea_is_reg ? 16 : 21;
                else cpu->d.cyc += Form == rm_form::reg ? 16 : 21;
                break;
            }
            const u32 target = checked_near_branch_target(cpu,
                cpu->template read_rm_form<u16, Form, AssumeHostMmu, AssumeHostMmu>());
            cpu->template cached_push16<AssumeHostMmu>(cpu->regs.IP);
            cpu->regs.EIP = target;
            if constexpr (Form == rm_form::dynamic) cpu->d.cyc += cpu->d.ea_is_reg ? 16 : 21;
            else cpu->d.cyc += Form == rm_form::reg ? 16 : 21;
            break;
        }
        case 3: { // CALL far indirect; reg form is #UD on 286
            if constexpr (Form == rm_form::reg) {
                if (traits::isa286) cpu->fault(6);
            } else if constexpr (Form == rm_form::dynamic) {
                if (cpu->d.ea_is_reg && traits::isa286) cpu->fault(6);
            }
            u32 new_off = osize32
                              ? cpu->template cached_read<u32, false, false, AssumeHostMmu>(cpu->d.ea_seg, cpu->d.ea_off)
                              : cpu->template cached_read<u16, false, false, AssumeHostMmu>(cpu->d.ea_seg, cpu->d.ea_off);
            u16 new_cs = cpu->template cached_read<u16, false, false, AssumeHostMmu>(
                cpu->d.ea_seg, cpu->succ(cpu->d.ea_off, osize32 ? 4 : 2));
            cpu->far_transfer(new_cs, new_off, true, cpu->regs.EIP);
            cpu->d.cyc += 37;
            break;
        }
        case 4: { // JMP near indirect
            if (osize32) {
                const u32 target = cpu->template read_rm_form<u32, Form, false, AssumeHostMmu>();
                if (traits::isa386 && target > cpu->segd[SEG_CS].limit) cpu->fault(13);
                cpu->regs.EIP = target;
            } else cpu->regs.EIP = checked_near_branch_target(cpu,
                cpu->template read_rm_form<u16, Form, false, AssumeHostMmu>());
            if constexpr (Form == rm_form::dynamic) cpu->d.cyc += cpu->d.ea_is_reg ? 11 : 18;
            else cpu->d.cyc += Form == rm_form::reg ? 11 : 18;
            break;
        }
        case 5: { // JMP far indirect; reg form is #UD on 286
            if constexpr (Form == rm_form::reg) {
                if (traits::isa286) cpu->fault(6);
            } else if constexpr (Form == rm_form::dynamic) {
                if (cpu->d.ea_is_reg && traits::isa286) cpu->fault(6);
            }
            u32 new_off = osize32
                              ? cpu->template cached_read<u32, false, false, AssumeHostMmu>(cpu->d.ea_seg, cpu->d.ea_off)
                              : cpu->template cached_read<u16, false, false, AssumeHostMmu>(cpu->d.ea_seg, cpu->d.ea_off);
            u16 new_cs = cpu->template cached_read<u16, false, false, AssumeHostMmu>(
                cpu->d.ea_seg, cpu->succ(cpu->d.ea_off, osize32 ? 4 : 2));
            cpu->far_transfer(new_cs, new_off, false, cpu->regs.EIP);
            cpu->d.cyc += 24;
            break;
        }
        case 7: // Group 5 /7 is reserved: 286+ raise #UD. 808x aliases PUSH.
            if (traits::isa286) cpu->fault(6);
            [[fallthrough]];
        case 6: { // PUSH r/m; PUSH SP pushes the decremented value
            if (osize32) {
                cpu->template cached_push32<AssumeHostMmu && !GuardedEdStack, GuardedEdStack>(
                    cpu->template read_rm_form<u32, Form, AssumeHostMmu, AssumeHostMmu>());
                if constexpr (Form == rm_form::dynamic) cpu->d.cyc += cpu->d.ea_is_reg ? 11 : 16;
                else cpu->d.cyc += Form == rm_form::reg ? 11 : 16;
                break;
            }
            u16 v = cpu->template read_rm_form<u16, Form, AssumeHostMmu, AssumeHostMmu>();
            if constexpr (Form == rm_form::reg) {
                if ((cpu->d.modrm & 7) == 4 && !traits::push_sp_original) v -= 2;
            } else if constexpr (Form == rm_form::dynamic) {
                if (cpu->d.ea_is_reg && (cpu->d.modrm & 7) == 4 && !traits::push_sp_original) v -= 2;
            }
            cpu->template cached_push16<AssumeHostMmu>(v);
            if constexpr (Form == rm_form::dynamic) cpu->d.cyc += cpu->d.ea_is_reg ? 11 : 16;
            else cpu->d.cyc += Form == rm_form::reg ? 11 : 16;
            break;
        }
        default: break;
    }
}

// 60 PUSHA / 61 POPA (186+)
template<variants V>
void core<V>::ins_pusha(core *cpu) {
    [[clang::always_inline]] ins_pusha_impl<false>(cpu);
}

template<variants V>
template<bool GuardedFlatHost>
void core<V>::ins_pusha_impl(core *cpu) {
    if (traits::isa386) { // 386 microcode writes the frame bottom-up (EDI slot first)
        bool ss32 = GuardedFlatHost || cpu->segd[SEG_SS].db;
        if (cpu->d.osize32) {
            u32 v[8] = {cpu->regs.EDI, cpu->regs.ESI, cpu->regs.EBP, cpu->regs.ESP, cpu->regs.EBX, cpu->regs.EDX, cpu->regs.ECX, cpu->regs.EAX};
            u32 base = ss32 ? cpu->regs.ESP - 32 : static_cast<u16>(cpu->regs.SP - 32);
            for (u32 i = 0; i < 8; i++) {
                if constexpr (GuardedFlatHost)
                    cpu->template cached_write<u32, true, false, true, true>(SEG_SS, base + i * 4, v[i]);
                else if (ss32) cpu->wr32s(base + i * 4, v[i]);
                else cpu->wr32(SEG_SS, static_cast<u16>(base + i * 4), v[i]);
            }
        } else {
            u16 v[8] = {cpu->regs.DI, cpu->regs.SI, cpu->regs.BP, cpu->regs.SP, cpu->regs.BX, cpu->regs.DX, cpu->regs.CX, cpu->regs.AX};
            u32 base = ss32 ? cpu->regs.ESP - 16 : static_cast<u16>(cpu->regs.SP - 16);
            for (u32 i = 0; i < 8; i++) {
                if constexpr (GuardedFlatHost)
                    cpu->template cached_write<u16, true, false, true, true>(SEG_SS, base + i * 2, v[i]);
                else if (ss32) cpu->wr16s(base + i * 2, v[i]);
                else cpu->wr16(SEG_SS, static_cast<u16>(base + i * 2), v[i]);
            }
        }
        if (ss32) cpu->regs.ESP -= cpu->d.osize32 ? 32 : 16;
        else cpu->regs.SP -= cpu->d.osize32 ? 32 : 16;
    } else {
        u16 orig_sp = cpu->regs.SP;
        cpu->push16(cpu->regs.AX);
        cpu->push16(cpu->regs.CX);
        cpu->push16(cpu->regs.DX);
        cpu->push16(cpu->regs.BX);
        cpu->push16(orig_sp);
        cpu->push16(cpu->regs.BP);
        cpu->push16(cpu->regs.SI);
        cpu->push16(cpu->regs.DI);
    }
    cpu->d.cyc += 19;
}

template<variants V>
void core<V>::ins_popa(core *cpu) {
    [[clang::always_inline]] ins_popa_impl<false>(cpu);
}

template<variants V>
template<bool GuardedFlatHost>
void core<V>::ins_popa_impl(core *cpu) {
    if constexpr (traits::isa386) {
        cpu->restart_eip_only = true;
        // Each completed data pop retires into its GPR: if a later read faults, hardware exposes
        // the partially updated register bank with the instruction-entry ESP.
        const SEGD stack_cache = cpu->segd[SEG_SS];
        u32 stack_esp = cpu->regs.ESP;
        const auto pop32_local = [&] {
            if constexpr (GuardedFlatHost) {
                const u32 value = cpu->template cached_read<u32, true, false, true, true>(SEG_SS, stack_esp);
                stack_esp += 4;
                return value;
            }
            return cpu->template staged_stack_pop<u32>(stack_cache, stack_esp);
        };
        const auto pop16_local = [&] {
            if constexpr (GuardedFlatHost) {
                const u16 value = cpu->template cached_read<u16, true, false, true, true>(SEG_SS, stack_esp);
                stack_esp += 2;
                return value;
            }
            return cpu->template staged_stack_pop<u16>(stack_cache, stack_esp);
        };
        if (cpu->d.osize32) {
            cpu->regs.EDI = pop32_local();
            cpu->regs.ESI = pop32_local();
            cpu->regs.EBP = pop32_local();
            (void)pop32_local(); // discarded ESP slot
            cpu->regs.EBX = pop32_local();
            cpu->regs.EDX = pop32_local();
            cpu->regs.ECX = pop32_local();
            cpu->regs.EAX = pop32_local();
        } else {
            cpu->regs.DI = pop16_local();
            cpu->regs.SI = pop16_local();
            cpu->regs.BP = pop16_local();
            (void)pop16_local(); // discarded SP slot
            cpu->regs.BX = pop16_local();
            cpu->regs.DX = pop16_local();
            cpu->regs.CX = pop16_local();
            cpu->regs.AX = pop16_local();
        }
        cpu->regs.ESP = stack_esp;
    } else if (cpu->d.osize32) {
        cpu->regs.EDI = cpu->pop32(); cpu->regs.ESI = cpu->pop32(); cpu->regs.EBP = cpu->pop32(); (void)cpu->pop32();
        cpu->regs.EBX = cpu->pop32(); cpu->regs.EDX = cpu->pop32(); cpu->regs.ECX = cpu->pop32(); cpu->regs.EAX = cpu->pop32();
    } else {
        cpu->regs.DI = cpu->pop16(); cpu->regs.SI = cpu->pop16(); cpu->regs.BP = cpu->pop16(); (void)cpu->pop16();
        cpu->regs.BX = cpu->pop16(); cpu->regs.DX = cpu->pop16(); cpu->regs.CX = cpu->pop16(); cpu->regs.AX = cpu->pop16();
    }
    cpu->d.cyc += 19;
}

// 63 ARPL r/m16, r16 (PM only, #UD in real/V86): if dest RPL < src RPL, raise it and set ZF.
template<variants V>
void core<V>::ins_arpl(core *cpu) {
    if (!(traits::isa386 && (cpu->regs.CR0 & 1)) || cpu->regs.F.VM) cpu->fault(6);
    cpu->fetch_modrm();
    // A destination in a segment that is not writable is #GP(0) even when the RPL is not
    // raised. Its null and limit faults are #GP too.
    if (!cpu->d.ea_is_reg && !cpu->segd[cpu->d.ea_seg].wr) cpu->fault_err(13, 0);
    u16 dest = cpu->read_rm16();
    u16 src = *cpu->reg16[(cpu->d.modrm >> 3) & 7];
    if ((dest & 3) < (src & 3)) {
        cpu->write_rm16((dest & ~3u) | (src & 3));
        cpu->regs.F.ZF = 1;
    } else cpu->regs.F.ZF = 0;
#if defined(PC_CI_RUNTIME_PROFILES)
    if (cpu->flag_profile) [[unlikely]]
        cpu->flag_profile->write(FP_ZF, flag_producer::logic_test);
#endif

    cpu->d.cyc += 20;
}

// 62 BOUND r16, m16&16 (186+): out of range -> #BR, fault-class
template<variants V>
void core<V>::ins_bound(core *cpu) {
    cpu->fetch_modrm();
    if (cpu->d.ea_is_reg) cpu->fault(6);
    if (cpu->d.osize32) {
        i32 idx32 = static_cast<i32>(*cpu->reg32[(cpu->d.modrm >> 3) & 7]);
        i32 lo32 = static_cast<i32>(cpu->rd32(cpu->d.ea_seg, cpu->d.ea_off));
        i32 hi32 = static_cast<i32>(cpu->rd32(cpu->d.ea_seg, cpu->succ(cpu->d.ea_off, 4)));
        if (idx32 < lo32 || idx32 > hi32) cpu->fault(5);
        cpu->d.cyc += 13;
        return;
    }
    i16 idx = static_cast<i16>(*cpu->reg16[(cpu->d.modrm >> 3) & 7]);
    i16 lo = static_cast<i16>(cpu->rd16(cpu->d.ea_seg, cpu->d.ea_off));
    i16 hi = static_cast<i16>(cpu->rd16(cpu->d.ea_seg, cpu->succ(cpu->d.ea_off, 2)));
    if (idx < lo || idx > hi) cpu->fault(5);
    cpu->d.cyc += 13;
}

// 68 PUSH imm16 / 6A PUSH imm8 (186+)
template<variants V>
void core<V>::ins_push_imm(core *cpu) {
    [[clang::always_inline]] ins_push_imm_impl<false>(cpu);
}

template<variants V>
template<bool GuardedFlatHost, bool GuardedEdHost>
void core<V>::ins_push_imm_impl(core *cpu) {
    if (cpu->d.osize32) {
        u32 v = (cpu->d.opcode & 2) ? static_cast<u32>(sign_extend<8>(cpu->immediate8())) : cpu->immediate32();
        cpu->template cached_push32<GuardedFlatHost, GuardedEdHost>(v);
    } else {
        u16 v = (cpu->d.opcode & 2) ? static_cast<u16>(sign_extend<8>(cpu->immediate8())) : cpu->immediate16();
        cpu->template cached_push16<GuardedFlatHost>(v);
    }
    cpu->d.cyc += 3;
}

// 69/6B IMUL r16, r/m16, imm (186+)
template<variants V>
void core<V>::ins_imul_imm(core *cpu) {
    cpu->fetch_modrm();
    if (cpu->d.osize32) {
        i64 b = (cpu->d.opcode & 2) ? static_cast<i64>(sign_extend<8>(cpu->immediate8())) : static_cast<i32>(cpu->immediate32());
        i64 a = static_cast<i32>(cpu->read_rm32());
        i64 r = a * b;
        u32 res = r & 0xFFFFFFFFu;
        *cpu->reg32[(cpu->d.modrm >> 3) & 7] = res;
        cpu->regs.F.CF = cpu->regs.F.OF = r != static_cast<i32>(res);
        if constexpr (!traits::isa686) {
            cpu->szp32(static_cast<u64>(r) >> 32);
            cpu->regs.F.AF = 1;
        }
#if defined(PC_CI_RUNTIME_PROFILES)
        if (cpu->flag_profile) [[unlikely]]
            cpu->flag_profile->write(traits::isa686 ? FP_CF | FP_OF : FP_ALL, flag_producer::mul_div);
#endif

        cpu->d.cyc += 22;
        return;
    }
    i32 b = (cpu->d.opcode & 2) ? static_cast<i32>(sign_extend<8>(cpu->immediate8())) : static_cast<i16>(cpu->immediate16());
    i32 a = static_cast<i16>(cpu->read_rm16());
    i32 r = a * b;
    u16 res = r & 0xFFFF;
    *cpu->reg16[(cpu->d.modrm >> 3) & 7] = res;
    cpu->regs.F.CF = cpu->regs.F.OF = r != static_cast<i16>(res);
    if constexpr (traits::isa686) {
        // Keep undefined SZPA resident.
    } else if (traits::isa286) {
        cpu->szp16(static_cast<u32>(r) >> 16);
        cpu->regs.F.AF = 1;
    } else cpu->szp16(res);
#if defined(PC_CI_RUNTIME_PROFILES)
    if (cpu->flag_profile) [[unlikely]]
        cpu->flag_profile->write(traits::isa686 ? FP_CF | FP_OF : FP_ALL, flag_producer::mul_div);
#endif

    cpu->d.cyc += 22;
}

// C0-C1 grp2 with imm8 count (186+)
template<variants V>
void core<V>::ins_grp2_imm(core *cpu) {
    [[clang::always_inline]] ins_grp2_imm_impl<-1, -1, rm_form::dynamic, -1>(cpu);
}

template<variants V>
template<i32 FixedOpcode, i32 FixedSubop, typename core<V>::rm_form Form, i32 FixedOsize,
         bool AssumeHostMmu>
void core<V>::ins_grp2_imm_impl(core *cpu) {
    cpu->template prepare_modrm<Form>();
    const u32 opcode = FixedOpcode >= 0 ? static_cast<u32>(FixedOpcode) : cpu->d.opcode;
    const u32 sop = FixedSubop >= 0 ? static_cast<u32>(FixedSubop) : (cpu->d.modrm >> 3) & 7;
    u32 count = cpu->immediate8();
    if (!traits::shift_count_unmasked) count &= 0x1F;
    const bool osize32 = FixedOsize >= 0 ? FixedOsize != 0 : cpu->d.osize32;
    if (traits::isa286 && count == 0) {
        const bool memory = Form == rm_form::memory ||
                            (Form == rm_form::dynamic && !cpu->d.ea_is_reg);
        if (memory) {
            const auto read_zero = [&]<typename T>() {
#if defined(EMUSYNE_X64_PARA)
                if constexpr (traits::isa686) {
                    // A zero count still probes permissions.
                    auto access = cpu->template resolve_rmw<T, false, AssumeHostMmu, !AssumeHostMmu>(
                        cpu->d.ea_seg, cpu->d.ea_off);
#if defined(PC_CI_ONE_WINDOW)
                    if (access.raw) cpu->commit_rmw(access, access.value);
#else
#endif
                    return;
                }
#endif
                (void)cpu->template cached_read<T, false, false, AssumeHostMmu>(cpu->d.ea_seg, cpu->d.ea_off);
            };
            if (traits::isa386 && (cpu->regs.CR0 & 1) && !cpu->regs.F.VM && !cpu->segd[cpu->d.ea_seg].wr)
                cpu->fault_err(13, 0);
            if (opcode & 1) {
                if (osize32)
                    read_zero.template operator()<u32>();
                else
                    read_zero.template operator()<u16>();
            } else {
                read_zero.template operator()<u8>();
            }
        }
        cpu->d.cyc += 6;
        return;
    }
    if (opcode & 1) {
        if (osize32) {
            if constexpr (Form == rm_form::memory) {
                auto access = cpu->template resolve_rmw<u32, false, AssumeHostMmu>(cpu->d.ea_seg, cpu->d.ea_off);
                const u32 result = cpu->shift32(sop, access.value, count);
                if (count != 0) cpu->commit_rmw(access, result);
            } else if constexpr (Form == rm_form::dynamic) {
                if (!cpu->d.ea_is_reg) {
                    auto access = cpu->template resolve_rmw<u32, false, AssumeHostMmu>(cpu->d.ea_seg, cpu->d.ea_off);
                    const u32 result = cpu->shift32(sop, access.value, count);
                    if (count != 0) cpu->commit_rmw(access, result);
                } else {
                    const u32 v = cpu->template read_rm_form<u32, Form, false, AssumeHostMmu>();
                    cpu->template write_rm_form<u32, Form, AssumeHostMmu>(cpu->shift32(sop, v, count));
                }
            } else {
                const u32 v = cpu->template read_rm_form<u32, Form, false, AssumeHostMmu>();
                cpu->template write_rm_form<u32, Form, AssumeHostMmu>(cpu->shift32(sop, v, count));
            }
            cpu->d.cyc += 6;
            return;
        }
        if constexpr (Form == rm_form::memory) {
            auto access = cpu->template resolve_rmw<u16, false, AssumeHostMmu>(cpu->d.ea_seg, cpu->d.ea_off);
            const u16 result = cpu->shift16(sop, access.value, count);
            if (!traits::isa286 || count != 0) cpu->commit_rmw(access, result);
        } else if constexpr (Form == rm_form::dynamic) {
            if (!cpu->d.ea_is_reg) {
                auto access = cpu->template resolve_rmw<u16, false, AssumeHostMmu>(cpu->d.ea_seg, cpu->d.ea_off);
                const u16 result = cpu->shift16(sop, access.value, count);
                if (!traits::isa286 || count != 0) cpu->commit_rmw(access, result);
            } else {
                const u16 v = cpu->template read_rm_form<u16, Form, false, AssumeHostMmu>();
                cpu->template write_rm_form<u16, Form, AssumeHostMmu>(cpu->shift16(sop, v, count));
            }
        } else {
            const u16 v = cpu->template read_rm_form<u16, Form, false, AssumeHostMmu>();
            cpu->template write_rm_form<u16, Form, AssumeHostMmu>(cpu->shift16(sop, v, count));
        }
    } else {
        if constexpr (Form == rm_form::memory) {
            auto access = cpu->template resolve_rmw<u8, false, AssumeHostMmu>(cpu->d.ea_seg, cpu->d.ea_off);
            const u8 result = cpu->shift8(sop, access.value, count);
            if (!traits::isa286 || count != 0) cpu->commit_rmw(access, result);
        } else if constexpr (Form == rm_form::dynamic) {
            if (!cpu->d.ea_is_reg) {
                auto access = cpu->template resolve_rmw<u8, false, AssumeHostMmu>(cpu->d.ea_seg, cpu->d.ea_off);
                const u8 result = cpu->shift8(sop, access.value, count);
                if (!traits::isa286 || count != 0) cpu->commit_rmw(access, result);
            } else {
                const u8 v = cpu->template read_rm_form<u8, Form, false, AssumeHostMmu>();
                cpu->template write_rm_form<u8, Form, AssumeHostMmu>(cpu->shift8(sop, v, count));
            }
        } else {
            const u8 v = cpu->template read_rm_form<u8, Form, false, AssumeHostMmu>();
            cpu->template write_rm_form<u8, Form, AssumeHostMmu>(cpu->shift8(sop, v, count));
        }
    }
    cpu->d.cyc += 6;
}

// C8 ENTER imm16, imm8 (186+)
template<variants V>
void core<V>::ins_enter(core *cpu) {
    [[clang::always_inline]] ins_enter_impl<false>(cpu);
}

template<variants V>
template<bool GuardedFlatHost>
void core<V>::ins_enter_impl(core *cpu) {
    u16 locals = cpu->immediate16();
    u32 level = cpu->immediate8() & 0x1F;
    const bool ss32 = GuardedFlatHost || cpu->segd[SEG_SS].db;
    const u32 width = cpu->d.osize32 ? 4 : 2;
    // The final local allocation changes SP but does not access the allocated bytes, while still
    // validating that the resulting stack offset lies inside SS.
    if (locals) {
        const u32 frame_bytes = width * (level + 1);
        const u32 final_sp = ss32 ? cpu->regs.ESP - frame_bytes - locals
                                  : static_cast<u16>(cpu->regs.SP - frame_bytes - locals);
        if constexpr (!GuardedFlatHost) cpu->span_chk(SEG_SS, final_sp, 1);
    }

    // Pentium: a fault restores the architectural entry state without undoing already-completed
    // memory writes.
    u32 temp_sp = ss32 ? cpu->regs.ESP : cpu->regs.SP;
    if (cpu->d.osize32) {
        const u32 old_ebp = cpu->regs.EBP;
        const auto temp_push = [&](u32 value) {
            temp_sp = ss32 ? temp_sp - 4 : static_cast<u16>(temp_sp - 4);
            if constexpr (GuardedFlatHost)
                cpu->template cached_write<u32, true, false, true, true>(SEG_SS, temp_sp, value);
            else if (ss32) cpu->wr32s(temp_sp, value);
            else cpu->wr32(SEG_SS, temp_sp, value);
        };
        temp_push(old_ebp);
        const u32 frame = ss32 ? temp_sp : (cpu->regs.ESP & 0xFFFF0000u) | temp_sp;
        if (level) {
            u32 source_bp = old_ebp;
            for (u32 i = 1; i < level; i++) {
                source_bp -= 4;
                const u32 value = GuardedFlatHost
                                      ? cpu->template cached_read<u32, true, false, true, true>(
                                            SEG_SS, source_bp)
                                      : (ss32 ? cpu->rd32s(source_bp)
                                              : cpu->rd32(SEG_SS, source_bp & 0xFFFFu));
                temp_push(value);
            }
            temp_push(frame);
        }
        temp_sp = ss32 ? temp_sp - locals : static_cast<u16>(temp_sp - locals);
        cpu->regs.EBP = frame;
        if (ss32) cpu->regs.ESP = temp_sp;
        else cpu->regs.SP = static_cast<u16>(temp_sp);
    } else {
        const u16 old_bp = cpu->regs.BP;
        const auto temp_push = [&](u16 value) {
            // Like PUSH, a word push that would straddle offset FFFF is #GP on the 286.
            if (traits::word_ffff_gp && !ss32 && temp_sp == 1) cpu->fault(13);
            temp_sp = ss32 ? temp_sp - 2 : static_cast<u16>(temp_sp - 2);
            if constexpr (GuardedFlatHost)
                cpu->template cached_write<u16, true, false, true, true>(SEG_SS, temp_sp, value);
            else if (ss32) cpu->wr16s(temp_sp, value);
            else cpu->wr16(SEG_SS, temp_sp, value);
        };
        temp_push(old_bp);
        const u16 frame = static_cast<u16>(temp_sp);
        if (level) {
            // The nested frame walk steps the frame pointer at the stack size, not the operand
            // size: a 32-bit stack reads [EBP - 2n], a 16-bit one [BP - 2n].
            u32 source_bp = ss32 ? cpu->regs.EBP : old_bp;
            for (u32 i = 1; i < level; i++) {
                source_bp = ss32 ? source_bp - 2 : static_cast<u16>(source_bp - 2);
                temp_push(GuardedFlatHost
                              ? cpu->template cached_read<u16, true, false, true, true>(SEG_SS, source_bp)
                              : (ss32 ? cpu->rd16s(source_bp) : cpu->rd16(SEG_SS, source_bp)));
            }
            temp_push(frame);
        }
        temp_sp = ss32 ? temp_sp - locals : static_cast<u16>(temp_sp - locals);
        cpu->regs.BP = frame;
        if (ss32) cpu->regs.ESP = temp_sp;
        else cpu->regs.SP = static_cast<u16>(temp_sp);
    }
    if constexpr (traits::timing_p5 || traits::timing_p6)
        cpu->d.cyc = 14 + level * 3;
    else cpu->d.cyc += 12 + level * 4;
}

// C9 LEAVE (186+)
template<variants V>
void core<V>::ins_leave(core *cpu) {
    [[clang::always_inline]] ins_leave_impl<false>(cpu);
}

template<variants V>
template<bool GuardedFlatHost>
void core<V>::ins_leave_impl(core *cpu) {
    if constexpr (traits::isa386) {
        const SEGD stack_cache = cpu->segd[SEG_SS];
        u32 stack_esp = GuardedFlatHost || stack_cache.db
                            ? cpu->regs.EBP
                            : (cpu->regs.ESP & 0xFFFF0000u) | cpu->regs.BP;
        const u32 stack_off = GuardedFlatHost || stack_cache.db
                                  ? stack_esp
                                  : static_cast<u16>(stack_esp);
        if (cpu->d.osize32) {
            const u32 value = GuardedFlatHost
                                  ? cpu->template cached_read<u32, true, false, true, true>(SEG_SS, stack_esp)
                                  : cpu->template staged_stack_read<u32>(stack_cache, stack_off);
            if (GuardedFlatHost || stack_cache.db) stack_esp += 4;
            else stack_esp = (stack_esp & 0xFFFF0000u) |
                             static_cast<u16>(stack_esp + 4);
            cpu->regs.ESP = stack_esp;
            cpu->regs.EBP = value;
        } else {
            const u16 value = GuardedFlatHost
                                  ? cpu->template cached_read<u16, true, false, true, true>(SEG_SS, stack_esp)
                                  : cpu->template staged_stack_read<u16>(stack_cache, stack_off);
            if (GuardedFlatHost || stack_cache.db) stack_esp += 2;
            else stack_esp = (stack_esp & 0xFFFF0000u) |
                             static_cast<u16>(stack_esp + 2);
            cpu->regs.ESP = stack_esp;
            cpu->regs.BP = value;
        }
    } else {
        cpu->regs.SP = cpu->regs.BP;
        cpu->regs.BP = cpu->pop16();
    }
    cpu->d.cyc += 5;
}

template<variants V>
void core<V>::ins_ud(core *cpu) {
    cpu->fault(6);
}

// 0F: 286 extended opcodes
template<variants V>
void core<V>::ins_0f(core *cpu) {
    [[clang::always_inline]] ins_0f_impl<-1, -1>(cpu);
}

template<variants V>
template<i32 FixedOpcode2, i32 FixedSubop, typename core<V>::rm_form Form, i32 FixedOsize,
         bool AssumeHostMmu>
void core<V>::ins_0f_impl(core *cpu) {
    const u8 op2 = FixedOpcode2 >= 0
                       ? static_cast<u8>(FixedOpcode2)
                       : cpu->executing_cell ? cpu->executing_cell->opcode2 : cpu->fetch8();
    if constexpr (FixedOpcode2 < 0) {
        cpu->d.opcode2 = op2;
    }
    // LOCK legal only on BTS/BTR/BTC, the 486's CMPXCHG/XADD, and the 586's CMPXCHG8B:
    // CMPXCHG8B requires /1 + a memory operand, else #UD.
    if (cpu->d.has_lock && traits::isa386 && op2 != 0xAB && op2 != 0xB3 && op2 != 0xBB && op2 != 0xBA &&
        !(traits::isa486 && (op2 == 0xB0 || op2 == 0xB1 || op2 == 0xC0 || op2 == 0xC1)) &&
        !(traits::isa586 && op2 == 0xC7))
        cpu->fault(6);
    switch (op2) {
        case 0x00: { // grp6: SLDT/STR/LLDT/LTR/VERR/VERW (PM system-segment ops)
            // Every one of these is protected-mode only. Real mode and V86 mode have no LDT or
            // task register to name, so all six are #UD there.
            if (!(cpu->regs.CR0 & 1) || cpu->regs.F.VM) cpu->fault(6);
            cpu->template prepare_modrm<Form>();
            const u32 sub = FixedSubop >= 0 ? static_cast<u32>(FixedSubop) : (cpu->d.modrm >> 3) & 7;
            switch (sub) {
                case 0: case 1: { // SLDT / STR
                    const u16 selector = sub == 0 ? cpu->regs.LDTR.sel : cpu->regs.TR.sel;
                    // A 32-bit register destination: P6 clears the high word; it is undefined
                    // before, and those parts keep it.
                    const bool osize32 = FixedOsize >= 0 ? FixedOsize != 0 : cpu->d.osize32;
                    if (traits::isa686 && osize32 && cpu->d.modrm >= 0xC0)
                        cpu->template write_rm_form<u32, Form>(selector);
                    else cpu->template write_rm_form<u16, Form>(selector);
                    cpu->d.cyc += 2;
                    break;
                }
                case 2: case 3: case 4: case 5: { // LLDT / LTR / VERR / VERW
                    if (sub <= 3 && cpu->cpl() != 0) cpu->fault(13);
                    const u16 sel = cpu->template read_rm_form<u16, Form>();
                    cpu->descriptor_instruction(0x00, sub, sel, false, 0);
                    cpu->d.cyc += sub <= 3 ? 17 : 10;
                    break;
                }
                default: cpu->fault(6);
            }
            break;
        }
        case 0x02: case 0x03: { // LAR / LSL
            if (!(cpu->regs.CR0 & 1) || cpu->regs.F.VM) cpu->fault(6);
            cpu->template prepare_modrm<Form>();
            const bool osize32 = FixedOsize >= 0 ? FixedOsize != 0 : cpu->d.osize32;
            // LAR/LSL always read a word selector; operand size controls only the destination.
            const u16 sel = cpu->template read_rm_form<u16, Form>();
            if (cpu->descriptor_instruction(op2, 0, sel, osize32, (cpu->d.modrm >> 3) & 7))
                cpu->d.cyc += 11;
            break;
        }
        case 0x01: { // grp7
            cpu->template prepare_modrm<Form>();
            const u32 sub = FixedSubop >= 0 ? static_cast<u32>(FixedSubop) : (cpu->d.modrm >> 3) & 7;
            switch (sub) {
                case 0: // SGDT m
                case 1: { // SIDT m
                    if constexpr (Form == rm_form::reg) cpu->fault(6);
                    else if constexpr (Form == rm_form::dynamic)
                        if (cpu->d.ea_is_reg) cpu->fault(6);
                    auto &t = sub == 0 ? cpu->regs.GDTR : cpu->regs.IDTR;
                    // DEST[0:15] = limit, DEST[16:47] = base: a word, then a dword, each limit-
                    // and page-checked as it is written. The 386 always stores all 32 base bits;
                    // operand size only affects whether a later LGDT/LIDT loads them. The 286
                    // writes words and stores the undefined high base byte as ones.
                    cpu->wr16(cpu->d.ea_seg, cpu->d.ea_off, t.limit);
                    const u32 base_off = cpu->succ(cpu->d.ea_off, 2);
                    if constexpr (traits::isa386) {
                        cpu->wr32(cpu->d.ea_seg, base_off, t.base);
                    } else {
                        cpu->wr16(cpu->d.ea_seg, base_off, static_cast<u16>(t.base));
                        cpu->wr16(cpu->d.ea_seg, cpu->succ(cpu->d.ea_off, 4),
                                  static_cast<u16>(0xFF00u | ((t.base >> 16) & 0xFF)));
                    }
                    cpu->d.cyc += 11;
                    break;
                }
                case 2: // LGDT m
                case 3: { // LIDT m
                    if constexpr (Form == rm_form::reg) cpu->fault(6);
                    else if constexpr (Form == rm_form::dynamic)
                        if (cpu->d.ea_is_reg) cpu->fault(6);
                    if ((cpu->regs.CR0 & 1) && cpu->cpl() != 0) cpu->fault(13);
                    auto &t = sub == 2 ? cpu->regs.GDTR : cpu->regs.IDTR;
                    // SRC[0:15] = limit, SRC[16:47] = base: the whole 48-bit operand is read, a
                    // word then a dword, whatever the operand size; o16 keeps 24 base bits. The
                    // 286 reads words.
                    const u16 limit = cpu->rd16(cpu->d.ea_seg, cpu->d.ea_off);
                    const u32 base_off = cpu->succ(cpu->d.ea_off, 2);
                    u32 base;
                    if constexpr (traits::isa386) {
                        base = cpu->rd32(cpu->d.ea_seg, base_off);
                    } else {
                        base = cpu->rd16(cpu->d.ea_seg, base_off);
                        base |= static_cast<u32>(
                            cpu->rd16(cpu->d.ea_seg, cpu->succ(cpu->d.ea_off, 4))) << 16;
                    }
                    bool full_base = false;
                    if constexpr (FixedOsize == 1) full_base = true;
                    else if constexpr (FixedOsize < 0) full_base = cpu->d.osize32;
                    if (!full_base) base &= 0x00FFFFFFu;
                    t.limit = limit;
                    t.base = base;
                    cpu->d.cyc += 11;
                    break;
                }
                case 4: // SMSW: a 32-bit register destination stores the full CR0 (386); else the low-16 MSW
                    if constexpr (Form == rm_form::reg && FixedOsize == 1)
                        *cpu->reg32[cpu->d.modrm & 7] = cpu->regs.CR0;
                    else if constexpr (Form == rm_form::dynamic) {
                        if (cpu->d.ea_is_reg && cpu->d.osize32) *cpu->reg32[cpu->d.modrm & 7] = cpu->regs.CR0;
                        else cpu->write_rm16(cpu->regs.CR0 & 0xFFFF);
                    } else
                        cpu->template write_rm_form<u16, Form>(cpu->regs.CR0 & 0xFFFF);
                    cpu->d.cyc += 2;
                    break;
                case 6: // LMSW: PE is sticky, settable, not clearable
                    if ((cpu->regs.CR0 & 1) && cpu->cpl() != 0) cpu->fault(13);
                    cpu->regs.CR0 = (cpu->regs.CR0 & ~0x000Eu) |
                               (cpu->template read_rm_form<u16, Form>() & 0x000F) | (cpu->regs.CR0 & 1);
                    cpu->native_mask_refresh();
                    cpu->d.cyc += 3;
                    break;
                case 7: // INVLPG m (486): flush one page's TLB entry
                    if (!traits::isa486 || Form == rm_form::reg ||
                        (Form == rm_form::dynamic && cpu->d.ea_is_reg)) cpu->fault(6);
                    if ((cpu->regs.CR0 & 1) && cpu->cpl() != 0) cpu->fault(13);
                    cpu->invalidate_tlb(cpu->phys(cpu->d.ea_seg, cpu->d.ea_off));
                    cpu->d.cyc += 12;
                    break;
                default: cpu->fault(6);
            }
            break;
        }
        case 0x06: // CLTS
            if ((cpu->regs.CR0 & 1) && cpu->cpl() != 0) cpu->fault(13);
            cpu->regs.CR0 &= ~0x0008u;
            cpu->native_mask_refresh();
            cpu->d.cyc += 2;
            break;
        default: {
            if (traits::isa_fxsr && ins_0fsse_impl<FixedOpcode2, FixedSubop, Form,
                                                 FixedOsize, AssumeHostMmu>(cpu)) break;
            if (traits::isa686 && ins_0f686_impl<FixedOpcode2, FixedSubop, Form,
                                                FixedOsize, AssumeHostMmu>(cpu)) break;
            if (traits::isa586 && ins_0f586_impl<FixedOpcode2, FixedSubop, Form,
                                                FixedOsize, AssumeHostMmu>(cpu)) break;
            if (traits::isa486 && ins_0f486_impl<FixedOpcode2, FixedSubop, Form,
                                                FixedOsize, AssumeHostMmu>(cpu)) break;
            if (traits::isa386 && ins_0f386_impl<FixedOpcode2, FixedSubop, Form,
                                                FixedOsize, AssumeHostMmu>(cpu)) break;
            cpu->fault(6);
        }
    }
}

#include "opcodes_simd.inc"

static bool cc_taken(const FLAGS_t &f, u8 cc) {
    bool r;
    switch ((cc >> 1) & 7) {
        case 0: r = f.OF; break;
        case 1: r = f.CF; break;
        case 2: r = f.ZF; break;
        case 3: r = f.CF || f.ZF; break;
        case 4: r = f.SF; break;
        case 5: r = f.get_PF(); break;
        case 6: r = f.SF != f.OF; break;
        default: r = f.ZF || (f.SF != f.OF); break;
    }
    return (cc & 1) ? !r : r;
}

template<variants V>
void core<V>::lock_check() {
    bool reg_dest = (d.modrm >> 6) == 3;
    u8 sub = (d.modrm >> 3) & 7;
    u8 op = d.opcode;
    bool lockable = false;
    if (op < 0x38 && (op & 7) < 2) lockable = true; // ADD..XOR rm,r (dest=rm; CMP row is not lockable)
    else if (op == 0x80 || op == 0x81 || op == 0x82 || op == 0x83) lockable = sub != 7; // grp1 except CMP
    else if (op == 0x86 || op == 0x87) lockable = true; // XCHG
    else if (op == 0xF6 || op == 0xF7) lockable = (sub == 2 || sub == 3); // NOT/NEG
    else if (op == 0xFE || op == 0xFF) lockable = (sub < 2); // INC/DEC
    else if (op == 0x0F) {
        u8 o2 = d.opcode2;
        if (o2 == 0xAB || o2 == 0xB3 || o2 == 0xBB) lockable = true; // BTS/BTR/BTC
        else if (o2 == 0xBA) lockable = sub >= 5; // grp8 BTS/BTR/BTC
        else if (traits::isa486 && (o2 == 0xB0 || o2 == 0xB1 || o2 == 0xC0 || o2 == 0xC1))
            lockable = true; // CMPXCHG / XADD
        else if (traits::isa586 && o2 == 0xC7) lockable = (sub == 1); // CMPXCHG8B m64 (grp9 /1).
        // LOCK CMPXCHG8B is legal on a memory operand; #UD only for a register dest.
    }
    if (!lockable || reg_dest) fault(6);
}

// An unmasked FPU exception has two possible routes to the operating system, and which one is
// taken is a property of the part and of CR0.NE:
//   486 with CR0.NE=1: the CPU reports it itself, as #MF, on this instruction.
//   486 with CR0.NE=0: the FPU drives FERR#, the chipset latches it into IRQ 13, and the CPU
//                      does not fault; execution continues and the interrupt arrives normally.
//   386 and earlier: there is no NE bit. The 387 is an external part wired to FERR#, so the
//                    external route is the only one that exists. Vector 16 is never generated
//                    natively by these; it is reached through the IRQ 13 handler.
template<variants V>
void core<V>::fpu_error() {
    if (traits::isa486 && (regs.CR0 & 0x20)) fault(16); // NE=1: reported internally as #MF
    if (!ferr) {
        X86_UNEMULATED("unmasked FPU exception with CR0.NE=0 and no FERR# sink wired: the error "
                       "is being dropped instead of raising IRQ 13 (sw=%04x)", fpu.sw);
        return;
    }
    ferr(bus_ptr, true);
}

template<variants V>
void core<V>::cpuid(core *cpu) {
    cpuid_impl<false>(cpu);
}

template<variants V>
template<bool DirectCell>
void core<V>::cpuid_impl(core *cpu) {
    auto value = cpuid_leaf<V>(cpu->regs.EAX, cpu->xbox_cpuid);
    if constexpr (traits::isa686) {
        if (cpu->regs.EAX == 1 && cpu->apic_present && cpu->apic_base.enabled()) value.edx |= 1u << 9;
    }
    cpu->regs.EAX = value.eax; cpu->regs.EBX = value.ebx;
    cpu->regs.ECX = value.ecx; cpu->regs.EDX = value.edx;
    if constexpr (!DirectCell) cpu->d.cyc += 14;
}

template<variants V>
bool core<V>::descriptor_instruction(u8 op2, u32 sub, u16 sel, bool osize32, u32 reg) {
    if (op2 == 0x00 && sub <= 3) { // LLDT / LTR: cache base+limit from the GDT descriptor
        auto &t = sub == 2 ? regs.LDTR : regs.TR;
        if (!(sel & 0xFFF8u)) {
            if (sub == 3) fault_err(13, 0); // null LTR is invalid; null LLDT invalidates LDTR
            t.sel = sel;
            t.base = 0;
            t.limit = 0;
            return true;
        }
        if (sel & 4) fault_err(13, sel & 0xFFFC); // both descriptors must live in GDT
        if (static_cast<u32>(sel & 0xFFF8u) + 7 > regs.GDTR.limit)
            fault_err(13, sel & 0xFFFC);
        u8 b[8];
        read_desc(sel, b);
        const u8 type = b[5] & 0x1F;
        if (sub == 2) {
            if (type != 0x02) fault_err(13, sel & 0xFFFC); // system LDT descriptor
        } else {
            if (type != 0x01 && type != 0x09)
                fault_err(13, sel & 0xFFFC); // available 16/32-bit TSS only
        }
        if (!(b[5] & 0x80)) fault_err(11, sel & 0xFFFC);
        const u32 base = b[2] | (b[3] << 8) | (b[4] << 16) | (static_cast<u32>(b[7]) << 24);
        u32 limit = b[0] | (b[1] << 8) | ((b[6] & 0x0F) << 16);
        if (b[6] & 0x80) limit = (limit << 12) | 0xFFF;
        // LTR's implicit Busy write can fault.
        if (sub == 3) tss_set_busy(sel, true);
        t.sel = sel;
        t.base = base;
        t.limit = limit;
        return true;
    }
    if (op2 == 0x00) { // VERR (readable) / VERW (writable): ZF = segment is accessible for it
        bool result = false;
        if (sel & 0xFFF8u) {
            u8 b[8]; read_desc(sel, b);
            bool sys = !(b[5] & 0x10), code = (b[5] & 0x08) != 0, conforming = code && (b[5] & 0x04);
            u8 dpl = (b[5] >> 5) & 3, rpl = sel & 3, curcpl = cpl();
            bool priv_ok = conforming || (dpl >= curcpl && dpl >= rpl);
            if ((b[5] & 0x80) && !sys && priv_ok) {
                if (sub == 4) result = !code || (b[5] & 0x02); // readable data/code
                else result = !code && (b[5] & 0x02); // writable data only
            }
        }
        regs.F.ZF = result;
#if defined(PC_CI_RUNTIME_PROFILES)
        if (flag_profile) [[unlikely]]
            flag_profile->write(FP_ZF, flag_producer::logic_test);
#endif
        return result;
    }
#if defined(PC_CI_RUNTIME_PROFILES)
    if (flag_profile) [[unlikely]]
        flag_profile->write(FP_ZF, flag_producer::logic_test);
#endif
    if (!(sel & 0xFFFCu)) { regs.F.ZF = 0; return false; }
    u32 tlim = (sel & 4) ? regs.LDTR.limit : regs.GDTR.limit;
    if (static_cast<u32>(sel & 0xFFF8u) + 7 > tlim) { regs.F.ZF = 0; return false; }
    u8 b[8];
    read_desc(sel, b);
    u8 type = b[5] & 0x1F;
    u8 dpl = (b[5] >> 5) & 3;
    bool conforming = (type & 0x1C) == 0x1C;
    if (!conforming && (dpl < cpl() || dpl < (sel & 3))) { regs.F.ZF = 0; return false; }
    bool valid;
    if (op2 == 0x02) {
        u8 system_type = type & 0x0F;
        valid = (type & 0x10) ||
                (system_type != 0x00 && system_type != 0x08 &&
                 system_type != 0x0A && system_type != 0x0D);
    } else {
        switch (type) {
            case 0x00: case 0x04: case 0x05: case 0x06:
            case 0x07: case 0x08: case 0x0A: case 0x0C:
            case 0x0D: case 0x0E: case 0x0F:
                valid = false;
                break;
            default:
                valid = true;
                break;
        }
    }
    if (!valid) { regs.F.ZF = 0; return false; }
    regs.F.ZF = 1;
    if (op2 == 0x02) { // LAR: access byte (o32 adds the flags nibble)
        // The 32-bit form is the descriptor's second dword masked by 00FFFF00, which keeps
        // all of byte 6, including limit bits 19:16 in its low nibble. Intel documents that
        // nibble as undefined, but Windows 95 reads the limit bits back out of it.
        if (osize32) *reg32[reg] = (static_cast<u32>(b[5]) << 8) | (static_cast<u32>(b[6]) << 16);
        else *reg16[reg] = static_cast<u16>(b[5]) << 8;
    } else { // LSL: expanded limit
        u32 lim = b[0] | (b[1] << 8) | ((b[6] & 0x0F) << 16);
        if (b[6] & 0x80) lim = (lim << 12) | 0xFFF;
        if (osize32) *reg32[reg] = lim;
        else *reg16[reg] = static_cast<u16>(lim);
    }
    return true;
}

template<variants V>
template<i32 FixedOpcode2, i32 FixedSubop, typename core<V>::rm_form Form, i32 FixedOsize,
         bool AssumeHostMmu>
[[gnu::always_inline]] bool core<V>::ins_0f586_impl(core *cpu) {
    const u8 op2 = FixedOpcode2 >= 0 ? static_cast<u8>(FixedOpcode2) : cpu->d.opcode2;
    switch (op2) {
        case 0x31: { // RDTSC
            // CR4.TSD restricts the instruction to CPL 0; it is readable anywhere otherwise.
            if ((cpu->regs.CR4 & 4) && (cpu->regs.CR0 & 1) && cpu->cpl() != 0) cpu->fault(13);
            const u64 tsc = cpu->ci_timestamp() + cpu->tsc_offset;
            cpu->regs.EAX = static_cast<u32>(tsc);
            cpu->regs.EDX = static_cast<u32>(tsc >> 32);
            cpu->d.cyc += 20;
            return true;
        }
        case 0xC7: { // grp9: CMPXCHG8B m64
            cpu->template prepare_modrm<Form>();
            const u32 sub = FixedSubop >= 0 ? static_cast<u32>(FixedSubop) : (cpu->d.modrm >> 3) & 7;
            if (sub != 1 || Form == rm_form::reg ||
                (Form == rm_form::dynamic && cpu->d.ea_is_reg))
                cpu->fault(6); // only /1, and only with a memory operand
            auto access = cpu->template resolve_rmw<u64, false, AssumeHostMmu>(cpu->d.ea_seg, cpu->d.ea_off);
            const u32 lo = static_cast<u32>(access.value);
            const u32 hi = static_cast<u32>(access.value >> 32);
            if (lo == cpu->regs.EAX && hi == cpu->regs.EDX) {
                cpu->commit_rmw(access, static_cast<u64>(cpu->regs.EBX) |
                                   (static_cast<u64>(cpu->regs.ECX) << 32));
                cpu->regs.F.ZF = 1;
            } else {
                // The destination is re-read into EDX:EAX, and written back as CMPXCHG's is: the
                // hardware's write cycle faults on a read-only page whatever the compare gave. ZF is
                // the only flag the instruction touches.
                cpu->commit_rmw(access, access.value);
                cpu->regs.EAX = lo;
                cpu->regs.EDX = hi;
                cpu->regs.F.ZF = 0;
            }
#if defined(PC_CI_RUNTIME_PROFILES)
            if (cpu->flag_profile) [[unlikely]]
                cpu->flag_profile->write(FP_ZF, flag_producer::logic_test);
#endif

            cpu->d.cyc += 10;
            return true;
        }
        default:
            return false;
    }
}

template<variants V>
template<i32 FixedOpcode2, i32 FixedSubop, typename core<V>::rm_form Form, i32 FixedOsize,
         bool AssumeHostMmu>
[[gnu::always_inline]] bool core<V>::ins_0f486_impl(core *cpu) {
    const u8 op2 = FixedOpcode2 >= 0 ? static_cast<u8>(FixedOpcode2) : cpu->d.opcode2;
    switch (op2) {
        case 0x08: // INVD
        case 0x09: // WBINVD
            if ((cpu->regs.CR0 & 1) && cpu->cpl() != 0) cpu->fault(13);
#if defined(PC_MEMORY_TIMING)
            if (cpu->memory_observer && cpu->memory_observer->active)
                for (auto &m : cpu->memory_observer->models) m.flush_caches(op2 == 0x09);
#endif
            cpu->d.cyc += 4;
            return true;
        case 0xA2:
            [[clang::always_inline]] cpuid(cpu);
            return true;
        case 0xB0: case 0xB1: { // CMPXCHG r/m, r
            cpu->template prepare_modrm<Form>();
            const u32 reg = (cpu->d.modrm >> 3) & 7;
            const bool osize32 = FixedOsize >= 0 ? FixedOsize != 0 : cpu->d.osize32;
            // The accumulator is compared against the destination; on a match the register source
            // replaces the destination, otherwise the destination replaces the accumulator. The
            // destination is written back on BOTH paths -- the bus cycle is a locked read-modify-
            // write either way, which is what makes this usable as a spinlock primitive.
            if (op2 == 0xB0) {
                if constexpr (Form == rm_form::memory) {
                    auto access = cpu->template resolve_rmw<u8, false, AssumeHostMmu>(cpu->d.ea_seg, cpu->d.ea_off);
                    const u8 dest = access.value;
                    const bool eq = cpu->regs.AL == dest;
                    const auto flags = cpu->template calculate_alu<u8>(ALU_sub, cpu->regs.AL, dest);
                    cpu->commit_rmw(access, eq ? *cpu->reg8[reg] : dest);
                    if (!eq) cpu->regs.AL = dest;
                    cpu->commit_alu(flags, ALU_sub);
                } else if constexpr (Form == rm_form::dynamic) {
                    if (!cpu->d.ea_is_reg) {
                        auto access = cpu->template resolve_rmw<u8, false, AssumeHostMmu>(cpu->d.ea_seg, cpu->d.ea_off);
                        const u8 dest = access.value;
                        const bool eq = cpu->regs.AL == dest;
                        const auto flags = cpu->template calculate_alu<u8>(ALU_sub, cpu->regs.AL, dest);
                        cpu->commit_rmw(access, eq ? *cpu->reg8[reg] : dest);
                        if (!eq) cpu->regs.AL = dest;
                        cpu->commit_alu(flags, ALU_sub);
                    } else {
                        const u8 dest = cpu->template read_rm_form<u8, Form, false, AssumeHostMmu>();
                        const bool eq = cpu->regs.AL == dest;
                        cpu->alu8(ALU_sub, cpu->regs.AL, dest);
                        cpu->template write_rm_form<u8, Form, AssumeHostMmu>(eq ? *cpu->reg8[reg] : dest);
                        if (!eq) cpu->regs.AL = dest;
                    }
                } else {
                    const u8 dest = cpu->template read_rm_form<u8, Form, false, AssumeHostMmu>();
                    const bool eq = cpu->regs.AL == dest;
                    cpu->alu8(ALU_sub, cpu->regs.AL, dest);
                    cpu->template write_rm_form<u8, Form, AssumeHostMmu>(eq ? *cpu->reg8[reg] : dest);
                    if (!eq) cpu->regs.AL = dest;
                }
            } else if (osize32) {
                if constexpr (Form == rm_form::memory) {
                    auto access = cpu->template resolve_rmw<u32, false, AssumeHostMmu>(cpu->d.ea_seg, cpu->d.ea_off);
                    const u32 dest = access.value;
                    const bool eq = cpu->regs.EAX == dest;
                    const auto flags = cpu->template calculate_alu<u32>(ALU_sub, cpu->regs.EAX, dest);
                    cpu->commit_rmw(access, eq ? *cpu->reg32[reg] : dest);
                    if (!eq) cpu->regs.EAX = dest;
                    cpu->commit_alu(flags, ALU_sub);
                } else if constexpr (Form == rm_form::dynamic) {
                    if (!cpu->d.ea_is_reg) {
                        auto access = cpu->template resolve_rmw<u32, false, AssumeHostMmu>(cpu->d.ea_seg, cpu->d.ea_off);
                        const u32 dest = access.value;
                        const bool eq = cpu->regs.EAX == dest;
                        const auto flags = cpu->template calculate_alu<u32>(ALU_sub, cpu->regs.EAX, dest);
                        cpu->commit_rmw(access, eq ? *cpu->reg32[reg] : dest);
                        if (!eq) cpu->regs.EAX = dest;
                        cpu->commit_alu(flags, ALU_sub);
                    } else {
                        const u32 dest = cpu->template read_rm_form<u32, Form, false, AssumeHostMmu>();
                        const bool eq = cpu->regs.EAX == dest;
                        cpu->alu32(ALU_sub, cpu->regs.EAX, dest);
                        cpu->template write_rm_form<u32, Form, AssumeHostMmu>(eq ? *cpu->reg32[reg] : dest);
                        if (!eq) cpu->regs.EAX = dest;
                    }
                } else {
                    const u32 dest = cpu->template read_rm_form<u32, Form, false, AssumeHostMmu>();
                    const bool eq = cpu->regs.EAX == dest;
                    cpu->alu32(ALU_sub, cpu->regs.EAX, dest);
                    cpu->template write_rm_form<u32, Form, AssumeHostMmu>(eq ? *cpu->reg32[reg] : dest);
                    if (!eq) cpu->regs.EAX = dest;
                }
            } else {
                if constexpr (Form == rm_form::memory) {
                    auto access = cpu->template resolve_rmw<u16, false, AssumeHostMmu>(cpu->d.ea_seg, cpu->d.ea_off);
                    const u16 dest = access.value;
                    const bool eq = cpu->regs.AX == dest;
                    const auto flags = cpu->template calculate_alu<u16>(ALU_sub, cpu->regs.AX, dest);
                    cpu->commit_rmw(access, eq ? *cpu->reg16[reg] : dest);
                    if (!eq) cpu->regs.AX = dest;
                    cpu->commit_alu(flags, ALU_sub);
                } else if constexpr (Form == rm_form::dynamic) {
                    if (!cpu->d.ea_is_reg) {
                        auto access = cpu->template resolve_rmw<u16, false, AssumeHostMmu>(cpu->d.ea_seg, cpu->d.ea_off);
                        const u16 dest = access.value;
                        const bool eq = cpu->regs.AX == dest;
                        const auto flags = cpu->template calculate_alu<u16>(ALU_sub, cpu->regs.AX, dest);
                        cpu->commit_rmw(access, eq ? *cpu->reg16[reg] : dest);
                        if (!eq) cpu->regs.AX = dest;
                        cpu->commit_alu(flags, ALU_sub);
                    } else {
                        const u16 dest = cpu->template read_rm_form<u16, Form, false, AssumeHostMmu>();
                        const bool eq = cpu->regs.AX == dest;
                        cpu->alu16(ALU_sub, cpu->regs.AX, dest);
                        cpu->template write_rm_form<u16, Form, AssumeHostMmu>(eq ? *cpu->reg16[reg] : dest);
                        if (!eq) cpu->regs.AX = dest;
                    }
                } else {
                    const u16 dest = cpu->template read_rm_form<u16, Form, false, AssumeHostMmu>();
                    const bool eq = cpu->regs.AX == dest;
                    cpu->alu16(ALU_sub, cpu->regs.AX, dest);
                    cpu->template write_rm_form<u16, Form, AssumeHostMmu>(eq ? *cpu->reg16[reg] : dest);
                    if (!eq) cpu->regs.AX = dest;
                }
            }
            cpu->d.cyc += 6;
            return true;
        }
        case 0xC0: case 0xC1: { // XADD r/m, r
            cpu->template prepare_modrm<Form>();
            const u32 reg = (cpu->d.modrm >> 3) & 7;
            const bool osize32 = FixedOsize >= 0 ? FixedOsize != 0 : cpu->d.osize32;
            // Source and destination can name the same register, XADD EAX, EAX, so the sum must
            // be committed last.
            if (op2 == 0xC0) {
                if constexpr (Form == rm_form::memory) {
                    auto access = cpu->template resolve_rmw<u8, false, AssumeHostMmu>(cpu->d.ea_seg, cpu->d.ea_off);
                    const u8 dst = access.value, src = *cpu->reg8[reg];
                    const auto result = cpu->template calculate_alu<u8>(ALU_add, dst, src);
                    cpu->commit_rmw(access, result.value);
                    *cpu->reg8[reg] = dst;
                    cpu->commit_alu(result, ALU_add);
                } else if constexpr (Form == rm_form::dynamic) {
                    if (!cpu->d.ea_is_reg) {
                        auto access = cpu->template resolve_rmw<u8, false, AssumeHostMmu>(cpu->d.ea_seg, cpu->d.ea_off);
                        const u8 dst = access.value, src = *cpu->reg8[reg];
                        const auto result = cpu->template calculate_alu<u8>(ALU_add, dst, src);
                        cpu->commit_rmw(access, result.value);
                        *cpu->reg8[reg] = dst;
                        cpu->commit_alu(result, ALU_add);
                    } else {
                        const u8 dst = cpu->template read_rm_form<u8, Form, false, AssumeHostMmu>(), src = *cpu->reg8[reg];
                        const u8 sum = cpu->alu8(ALU_add, dst, src);
                        *cpu->reg8[reg] = dst;
                        cpu->template write_rm_form<u8, Form, AssumeHostMmu>(sum);
                    }
                } else {
                    const u8 dst = cpu->template read_rm_form<u8, Form, false, AssumeHostMmu>(), src = *cpu->reg8[reg];
                    const u8 sum = cpu->alu8(ALU_add, dst, src);
                    *cpu->reg8[reg] = dst;
                    cpu->template write_rm_form<u8, Form, AssumeHostMmu>(sum);
                }
            } else if (osize32) {
                if constexpr (Form == rm_form::memory) {
                    auto access = cpu->template resolve_rmw<u32, false, AssumeHostMmu>(cpu->d.ea_seg, cpu->d.ea_off);
                    const u32 dst = access.value, src = *cpu->reg32[reg];
                    const auto result = cpu->template calculate_alu<u32>(ALU_add, dst, src);
                    cpu->commit_rmw(access, result.value);
                    *cpu->reg32[reg] = dst;
                    cpu->commit_alu(result, ALU_add);
                } else if constexpr (Form == rm_form::dynamic) {
                    if (!cpu->d.ea_is_reg) {
                        auto access = cpu->template resolve_rmw<u32, false, AssumeHostMmu>(cpu->d.ea_seg, cpu->d.ea_off);
                        const u32 dst = access.value, src = *cpu->reg32[reg];
                        const auto result = cpu->template calculate_alu<u32>(ALU_add, dst, src);
                        cpu->commit_rmw(access, result.value);
                        *cpu->reg32[reg] = dst;
                        cpu->commit_alu(result, ALU_add);
                    } else {
                        const u32 dst = cpu->template read_rm_form<u32, Form, false, AssumeHostMmu>(), src = *cpu->reg32[reg];
                        const u32 sum = cpu->alu32(ALU_add, dst, src);
                        *cpu->reg32[reg] = dst;
                        cpu->template write_rm_form<u32, Form, AssumeHostMmu>(sum);
                    }
                } else {
                    const u32 dst = cpu->template read_rm_form<u32, Form, false, AssumeHostMmu>(), src = *cpu->reg32[reg];
                    const u32 sum = cpu->alu32(ALU_add, dst, src);
                    *cpu->reg32[reg] = dst;
                    cpu->template write_rm_form<u32, Form, AssumeHostMmu>(sum);
                }
            } else {
                if constexpr (Form == rm_form::memory) {
                    auto access = cpu->template resolve_rmw<u16, false, AssumeHostMmu>(cpu->d.ea_seg, cpu->d.ea_off);
                    const u16 dst = access.value, src = *cpu->reg16[reg];
                    const auto result = cpu->template calculate_alu<u16>(ALU_add, dst, src);
                    cpu->commit_rmw(access, result.value);
                    *cpu->reg16[reg] = dst;
                    cpu->commit_alu(result, ALU_add);
                } else if constexpr (Form == rm_form::dynamic) {
                    if (!cpu->d.ea_is_reg) {
                        auto access = cpu->template resolve_rmw<u16, false, AssumeHostMmu>(cpu->d.ea_seg, cpu->d.ea_off);
                        const u16 dst = access.value, src = *cpu->reg16[reg];
                        const auto result = cpu->template calculate_alu<u16>(ALU_add, dst, src);
                        cpu->commit_rmw(access, result.value);
                        *cpu->reg16[reg] = dst;
                        cpu->commit_alu(result, ALU_add);
                    } else {
                        const u16 dst = cpu->template read_rm_form<u16, Form, false, AssumeHostMmu>(), src = *cpu->reg16[reg];
                        const u16 sum = cpu->alu16(ALU_add, dst, src);
                        *cpu->reg16[reg] = dst;
                        cpu->template write_rm_form<u16, Form, AssumeHostMmu>(sum);
                    }
                } else {
                    const u16 dst = cpu->template read_rm_form<u16, Form, false, AssumeHostMmu>(), src = *cpu->reg16[reg];
                    const u16 sum = cpu->alu16(ALU_add, dst, src);
                    *cpu->reg16[reg] = dst;
                    cpu->template write_rm_form<u16, Form, AssumeHostMmu>(sum);
                }
            }
            cpu->d.cyc += 4;
            return true;
        }
        case 0xC8: case 0xC9: case 0xCA: case 0xCB:
        case 0xCC: case 0xCD: case 0xCE: case 0xCF: { // BSWAP r32
            const u32 r = op2 & 7;
            if (cpu->d.osize32) {
                const u32 v = *cpu->reg32[r];
                *cpu->reg32[r] = (v >> 24) | ((v >> 8) & 0x0000FF00u) |
                            ((v << 8) & 0x00FF0000u) | (v << 24);
            } else {
                // A 16-bit operand size is architecturally undefined. The part zeroes the register
                // rather than half-swapping it.
                *cpu->reg16[r] = 0;
            }
            cpu->d.cyc += 1;
            return true;
        }
        default:
            return false;
    }
}

template<variants V>
template<i32 FixedOpcode2, i32 FixedSubop, typename core<V>::rm_form Form, i32 FixedOsize,
         bool AssumeHostMmu>
[[gnu::always_inline]] bool core<V>::ins_0f386_impl(core *cpu) {
    const u8 op2 = FixedOpcode2 >= 0 ? static_cast<u8>(FixedOpcode2) : cpu->d.opcode2;
    if (op2 == 0xFF) { // reserved: #UD
        if (!cpu->hypercall) return false;
        if (cpu->executing_cell &&
            (cpu->executing_cell->immediate0 & decoded_hypercall_two_byte_ud))
            return false;
        if (!cpu->executing_cell) {
            const u32 third_linear = cpu->segd[SEG_CS].base + cpu->regs.EIP;
            const u32 opcode2_linear = third_linear - 1;
            native_hypercall_header header{};
            memcpy(&header, cpu->hypercall_acceleration.bytes.data(), sizeof(header));
            const u32 callsite = cpu->segd[SEG_CS].base + cpu->d.start_IP;
            const bool registered_callsite =
                header.registered && callsite >= header.image_base &&
                callsite - header.image_base < header.image_size;
            if ((opcode2_linear >> 12) != (third_linear >> 12) &&
                !registered_callsite)
                return false;
        }
        u8 fn = cpu->immediate8();
        if (!cpu->call_hypercall(fn)) return false;
        cpu->d.cyc += 20;
        return true;
    }
    if (op2 >= 0x80 && op2 <= 0x8F) { // Jcc rel16/32
        i32 disp = cpu->d.osize32 ? static_cast<i32>(cpu->immediate32()) : static_cast<i16>(cpu->immediate16());
#if defined(PC_CI_RUNTIME_PROFILES)
        if (cpu->flag_profile) [[unlikely]] {
            const u32 condition = (op2 >> 1) & 7;
            static constexpr u8 masks[] = {
                FP_OF, FP_CF, FP_ZF, static_cast<u8>(FP_CF | FP_ZF), FP_SF, FP_PF,
                static_cast<u8>(FP_SF | FP_OF), static_cast<u8>(FP_ZF | FP_SF | FP_OF),
            };
            static constexpr flag_consumer consumers[] = {
                flag_consumer::jcc_o, flag_consumer::jcc_b, flag_consumer::jcc_e,
                flag_consumer::jcc_be, flag_consumer::jcc_s, flag_consumer::jcc_p,
                flag_consumer::jcc_l, flag_consumer::jcc_le,
            };
            cpu->flag_profile->read(masks[condition], consumers[condition]);
        }
#endif

        if (cc_taken(cpu->regs.F, op2 & 0x0F)) {
            cpu->regs.EIP = checked_near_branch_target(cpu, cpu->regs.EIP + disp);
        }
        cpu->d.cyc += 3;
        return true;
    }
    if (op2 >= 0x90 && op2 <= 0x9F) { // SETcc r/m8
        cpu->template prepare_modrm<Form>();
#if defined(PC_CI_RUNTIME_PROFILES)
        if (cpu->flag_profile) [[unlikely]] {
            const u32 condition = (op2 >> 1) & 7;
            static constexpr u8 masks[] = {
                FP_OF, FP_CF, FP_ZF, static_cast<u8>(FP_CF | FP_ZF), FP_SF, FP_PF,
                static_cast<u8>(FP_SF | FP_OF), static_cast<u8>(FP_ZF | FP_SF | FP_OF),
            };
            static constexpr flag_consumer consumers[] = {
                flag_consumer::jcc_o, flag_consumer::jcc_b, flag_consumer::jcc_e,
                flag_consumer::jcc_be, flag_consumer::jcc_s, flag_consumer::jcc_p,
                flag_consumer::jcc_l, flag_consumer::jcc_le,
            };
            cpu->flag_profile->read(masks[condition], consumers[condition]);
        }
#endif

        cpu->template write_rm_form<u8, Form, AssumeHostMmu>(cc_taken(cpu->regs.F, op2 & 0x0F) ? 1 : 0);
        cpu->d.cyc += 4;
        return true;
    }
    switch (op2) {
        case 0x20: case 0x22: { // MOV r32 <-> CRn (386 ignores mod bits; r/m still selects a GPR)
            const u8 m = cpu->raw_modrm();
            const u32 crn = (m >> 3) & 7;
            u32 rm = m & 7;
            u32 *cr = crn == 0 ? &cpu->regs.CR0 : crn == 2 ? &cpu->regs.CR2 : crn == 3                                 ? &cpu->regs.CR3 :
                      (crn == 4 && traits::isa586)             ? &cpu->regs.CR4 : nullptr;
            if (!cr) cpu->fault(6);
            if ((cpu->regs.CR0 & 1) && cpu->cpl() != 0) cpu->fault(13);
            if (op2 == 0x20) {
                *cpu->reg32[rm] = *cr;
            } else {
                u32 value = *cpu->reg32[rm];
                if (crn == 0) {
                    value &= traits::cr0_mask; // 386: PG/ET/TS/EM/MP/PE. 486 adds NE, WP, AM, NW/CD
                    if ((value & 0x80000000u) && !(value & 1)) cpu->fault(13); // paging requires PE
                } else if (crn == 3) {
                    value &= 0xFFFFF000u;
                }
                if (crn == 0) cpu->write_cr0(value);
                else if (crn == 3) cpu->write_cr3(value);
                else if (crn == 4) cpu->write_cr4(value);
                else *cr = value;
            }
            cpu->d.cyc += 5;
            return true;
        }
        case 0x21: case 0x23: { // MOV r32 <-> DRn
            const u8 m = cpu->raw_modrm();
            const u32 drn = (m >> 3) & 7;
            u32 rm = m & 7;
            u32 *dr = drn == 0 ? &cpu->regs.DR0 : drn == 1 ? &cpu->regs.DR1 :
                      drn == 2                                 ? &cpu->regs.DR2 : drn == 3                                 ? &cpu->regs.DR3 :
                      drn == 4 || drn == 6                     ? &cpu->regs.DR6 :
                      drn == 5 || drn == 7                     ? &cpu->regs.DR7 : nullptr;
            if (!dr) cpu->fault(6);
            if ((cpu->regs.CR0 & 1) && cpu->cpl() != 0) cpu->fault(13);
            if (op2 == 0x21) *cpu->reg32[rm] = *dr;
            else {
                if ((drn == 5 || drn == 7) && (*cpu->reg32[rm] & 0xFFu))
                    X86_UNEMULATED("DR7=%08x arms a hardware breakpoint, but this core never "
                                   "compares addresses against DR0-DR3: it will never fire",
                                   *cpu->reg32[rm]);
                *dr = *cpu->reg32[rm];
            }
            cpu->d.cyc += 12;
            return true;
        }
        case 0xA0: cpu->push_seg(cpu->regs.FS); return true;
        case 0xA1: {
            u32 stack_esp = cpu->regs.ESP;
            const u16 selector = cpu->pop_seg(stack_esp);
            cpu->set_seg(SEG_FS, selector, true);
            cpu->regs.ESP = stack_esp;
            return true;
        }
        case 0xA8: cpu->push_seg(cpu->regs.GS); return true;
        case 0xA9: {
            u32 stack_esp = cpu->regs.ESP;
            const u16 selector = cpu->pop_seg(stack_esp);
            cpu->set_seg(SEG_GS, selector, true);
            cpu->regs.ESP = stack_esp;
            return true;
        }
        case 0xA3: cpu->template bit_op_impl<0, Form, FixedOsize, AssumeHostMmu>(0, false, false); return true;
        case 0xAB: cpu->template bit_op_impl<1, Form, FixedOsize, AssumeHostMmu>(1, false, false); return true;
        case 0xB3: cpu->template bit_op_impl<2, Form, FixedOsize, AssumeHostMmu>(2, false, false); return true;
        case 0xBB: cpu->template bit_op_impl<3, Form, FixedOsize, AssumeHostMmu>(3, false, false); return true;
        case 0xBA: { // grp8: op derived from modrm.reg
            if constexpr (FixedSubop >= 0) {
                if constexpr (FixedSubop < 4) {
                    cpu->template prepare_modrm<Form>();
                    cpu->fault(6);
                }
                else cpu->template bit_op_impl<FixedSubop - 4, Form, FixedOsize, AssumeHostMmu>(0, true, false);
            } else {
                cpu->bit_op(0, true, true);
            }
            return true;
        }
        case 0xA4: case 0xA5:
            cpu->template shld<true, Form, FixedOsize, FixedOpcode2, AssumeHostMmu>();
            return true;
        case 0xAC: case 0xAD:
            cpu->template shld<false, Form, FixedOsize, FixedOpcode2, AssumeHostMmu>();
            return true;
        case 0xAF: {
            cpu->template prepare_modrm<Form>();
            const bool osize32 = FixedOsize >= 0 ? FixedOsize != 0 : cpu->d.osize32;
            if (osize32) {
                i64 a = static_cast<i32>(*cpu->reg32[(cpu->d.modrm >> 3) & 7]);
                i64 b = static_cast<i32>(cpu->template read_rm_form<u32, Form, false, AssumeHostMmu>());
                i64 r = a * b;
                u32 res = r & 0xFFFFFFFFu;
                *cpu->reg32[(cpu->d.modrm >> 3) & 7] = res;
                cpu->regs.F.CF = cpu->regs.F.OF = r != static_cast<i32>(res);
                if constexpr (!traits::isa686) {
                    cpu->szp32(static_cast<u64>(r) >> 32);
                    cpu->regs.F.AF = 1;
                }
            } else {
                i32 a = static_cast<i16>(*cpu->reg16[(cpu->d.modrm >> 3) & 7]);
                i32 b = static_cast<i16>(cpu->template read_rm_form<u16, Form, false, AssumeHostMmu>());
                i32 r = a * b;
                u16 res = r & 0xFFFF;
                *cpu->reg16[(cpu->d.modrm >> 3) & 7] = res;
                cpu->regs.F.CF = cpu->regs.F.OF = r != static_cast<i16>(res);
                if constexpr (!traits::isa686) {
                    cpu->szp16(static_cast<u32>(r) >> 16);
                    cpu->regs.F.AF = 1;
                }
            }
#if defined(PC_CI_RUNTIME_PROFILES)
            if (cpu->flag_profile) [[unlikely]]
                cpu->flag_profile->write(traits::isa686 ? FP_CF | FP_OF : FP_ALL, flag_producer::mul_div);
#endif

            return true;
        }
        case 0xB6: case 0xB7: {
            cpu->template prepare_modrm<Form>();
            const bool osize32 = FixedOsize >= 0 ? FixedOsize != 0 : cpu->d.osize32;
            u32 v = (op2 & 1) ? cpu->template read_rm_form<u16, Form, false, AssumeHostMmu>()
                               : cpu->template read_rm_form<u8, Form, false, AssumeHostMmu>();
            if (osize32) *cpu->reg32[(cpu->d.modrm >> 3) & 7] = v;
            else *cpu->reg16[(cpu->d.modrm >> 3) & 7] = v;
            return true;
        }
        case 0xBE: case 0xBF: {
            cpu->template prepare_modrm<Form>();
            const bool osize32 = FixedOsize >= 0 ? FixedOsize != 0 : cpu->d.osize32;
            u32 v = (op2 & 1)
                        ? static_cast<u32>(sign_extend<16>(
                              cpu->template read_rm_form<u16, Form, false, AssumeHostMmu>()))
                        : static_cast<u32>(sign_extend<8>(
                              cpu->template read_rm_form<u8, Form, false, AssumeHostMmu>()));
            if (osize32) *cpu->reg32[(cpu->d.modrm >> 3) & 7] = v;
            else *cpu->reg16[(cpu->d.modrm >> 3) & 7] = v & 0xFFFF;
            return true;
        }
        case 0xBC: case 0xBD: {
            cpu->template prepare_modrm<Form>();
            const bool osize32 = FixedOsize >= 0 ? FixedOsize != 0 : cpu->d.osize32;
            u32 src = osize32 ? cpu->template read_rm_form<u32, Form, false, AssumeHostMmu>()
                              : cpu->template read_rm_form<u16, Form, false, AssumeHostMmu>();
            u32 bits = osize32 ? 32 : 16;
            cpu->regs.F.ZF = src == 0;
            if (src) {
                u32 idx = 0;
                if (op2 == 0xBC) { while (!((src >> idx) & 1)) idx++; }
                else { idx = bits - 1; while (!((src >> idx) & 1)) idx--; }
                if (osize32) *cpu->reg32[(cpu->d.modrm >> 3) & 7] = idx;
                else *cpu->reg16[(cpu->d.modrm >> 3) & 7] = idx;
            }
#if defined(PC_CI_RUNTIME_PROFILES)
            if (cpu->flag_profile) [[unlikely]]
                cpu->flag_profile->write(FP_ZF, flag_producer::logic_test);
#endif

            return true;
        }
        case 0xB2: case 0xB4: case 0xB5: {
            cpu->template prepare_modrm<Form>();
            if (Form == rm_form::reg || (Form == rm_form::dynamic && cpu->d.ea_is_reg))
                cpu->fault(6); // LSS/LFS/LGS require a memory operand
            const bool osize32 = FixedOsize >= 0 ? FixedOsize != 0 : cpu->d.osize32;
            u16 s;
            u32 value;
            if (osize32) {
                value = cpu->template cached_read<u32, false, false, AssumeHostMmu>(cpu->d.ea_seg, cpu->d.ea_off);
                s = cpu->template cached_read<u16, false, false, AssumeHostMmu>(
                    cpu->d.ea_seg, cpu->succ(cpu->d.ea_off, 4));
            } else {
                value = cpu->template cached_read<u16, false, false, AssumeHostMmu>(cpu->d.ea_seg, cpu->d.ea_off);
                s = cpu->template cached_read<u16, false, false, AssumeHostMmu>(
                    cpu->d.ea_seg, cpu->succ(cpu->d.ea_off, 2));
            }
            cpu->set_seg(op2 == 0xB2 ? SEG_SS : op2 == 0xB4 ? SEG_FS : SEG_GS, s, true);
            if (osize32) *cpu->reg32[(cpu->d.modrm >> 3) & 7] = value;
            else *cpu->reg16[(cpu->d.modrm >> 3) & 7] = static_cast<u16>(value);
            return true;
        }
        default: return false;
    }
}

template<variants V>
void core<V>::push_seg(u16 s) {
    if (d.osize32) push32(s);
    else push16(s);
}

template<variants V>
u16 core<V>::pop_seg(u32 &esp) {
    if constexpr (!traits::isa386) {
        if (traits::word_ffff_gp && static_cast<u16>(esp) == 0xFFFF) fault(13);
        const u16 value = rd16(SEG_SS, static_cast<u16>(esp));
        esp = (esp & 0xFFFF0000u) | static_cast<u16>(esp + 2);
        return value;
    }
    const SEGD stack_cache = segd[SEG_SS];
    if (d.osize32) { // 386: reads only a word (SP=FFFE does not cross the limit), but ESP steps by 4
        const u32 off = stack_cache.db ? esp : static_cast<u16>(esp);
        const u16 value = staged_stack_read<u16>(stack_cache, off);
        if (stack_cache.db) esp += 4;
        else esp = (esp & 0xFFFF0000u) | static_cast<u16>(esp + 4);
        return value;
    }
    return staged_stack_pop<u16>(stack_cache, esp);
}

// BT/BTS/BTR/BTC. op: 0=BT 1=BTS 2=BTR 3=BTC.
template<variants V>
void core<V>::bit_op(u32 op, bool imm, bool grp8) {
    bit_op_impl<-1, rm_form::dynamic, -1>(op, imm, grp8);
}

template<variants V>
template<i32 FixedOp, typename core<V>::rm_form Form, i32 FixedOsize, bool AssumeHostMmu>
void core<V>::bit_op_impl(u32 op, bool imm, bool grp8) {
    prepare_modrm<Form>();
    if constexpr (FixedOp >= 0) {
        op = FixedOp;
    } else if (grp8) {
        u32 sub = (d.modrm >> 3) & 7;
        if (sub < 4) fault(6);
        op = sub - 4;
    }
    u32 bit;
    const bool osize32 = FixedOsize >= 0 ? FixedOsize != 0 : d.osize32;
    if (imm) bit = immediate8();
    else bit = osize32 ? *reg32[(d.modrm >> 3) & 7] : *reg16[(d.modrm >> 3) & 7];
    const u32 width = osize32 ? 32 : 16;
    const bool rm_is_reg = Form == rm_form::reg ||
                           (Form == rm_form::dynamic && d.ea_is_reg);
    if (rm_is_reg) {
        bit &= (width - 1);
        u32 v = osize32 ? *reg32[d.modrm & 7] : *reg16[d.modrm & 7];
        regs.F.CF = (v >> bit) & 1;
        if (op == 1) v |= 1u << bit;
        else if (op == 2) v &= ~(1u << bit);
        else if (op == 3) v ^= 1u << bit;
        if (op) {
            if (osize32) *reg32[d.modrm & 7] = v;
            else *reg16[d.modrm & 7] = v;
        }
    } else {
        // memory BT: the register bit-offset is SIGNED (16- or 32-bit); imm is unsigned 0..width-1.
        // Accesses are operand-width-granular (the 386 reads/writes the whole word/dword, so an
        // element at the segment limit faults even though the selected BYTE would fit).
        i32 sbit = imm ? static_cast<i32>(bit & (width - 1))
                       : (osize32 ? static_cast<i32>(bit)
                                  : static_cast<i32>(sign_extend<16>(bit)));
        u32 elemoff = d.ea_off + (osize32 ? (sbit >> 5) * 4 : (sbit >> 4) * 2);
        if (!d.asize32) elemoff &= 0xFFFF; // element address wraps at the address size
        u32 bitpos = sbit & (width - 1);
        if (op) {
            if (osize32) {
                auto access = resolve_rmw<u32, false, AssumeHostMmu>(d.ea_seg, elemoff);
                u32 v = access.value;
                const bool cf = (v >> bitpos) & 1;
                if (op == 1) v |= 1u << bitpos;
                else if (op == 2) v &= ~(1u << bitpos);
                else v ^= 1u << bitpos;
                commit_rmw(access, v);
                regs.F.CF = cf;
            } else {
                auto access = resolve_rmw<u16, false, AssumeHostMmu>(d.ea_seg, elemoff);
                u16 v = access.value;
                const bool cf = (v >> bitpos) & 1;
                if (op == 1) v |= static_cast<u16>(1u << bitpos);
                else if (op == 2) v &= static_cast<u16>(~(1u << bitpos));
                else v ^= static_cast<u16>(1u << bitpos);
                commit_rmw(access, v);
                regs.F.CF = cf;
            }
        } else {
            const u32 v = osize32
                              ? cached_read<u32, false, false, AssumeHostMmu>(d.ea_seg, elemoff)
                              : cached_read<u16, false, false, AssumeHostMmu>(d.ea_seg, elemoff);
            regs.F.CF = (v >> bitpos) & 1;
        }
    }
#if defined(PC_CI_RUNTIME_PROFILES)
    if (flag_profile) [[unlikely]]
        flag_profile->write(FP_CF, flag_producer::shift);
#endif

    d.cyc += 6; // BT-family: CF = selected bit; OF/SF/ZF/AF/PF undefined
}

// SHLD/SHRD r/m, reg, imm8|CL.
template<variants V>
template<bool Left, typename core<V>::rm_form Form, i32 FixedOsize, i32 FixedOpcode2,
         bool AssumeHostMmu>
void core<V>::shld() {
    prepare_modrm<Form>();
    u32 count;
    const u8 opcode2 = FixedOpcode2 >= 0 ? static_cast<u8>(FixedOpcode2) : d.opcode2;
    if (opcode2 == 0xA4 || opcode2 == 0xAC) count = immediate8();
    else count = regs.CL;
    count &= 0x1F;
    const bool osize32 = FixedOsize >= 0 ? FixedOsize != 0 : d.osize32;
    if (count == 0) {
        const bool memory = Form == rm_form::memory ||
                            (Form == rm_form::dynamic && !d.ea_is_reg);
        if (memory && traits::isa386 && (regs.CR0 & 1) && !regs.F.VM &&
            !segd[d.ea_seg].wr)
            fault_err(13, 0);
#if defined(EMUSYNE_X64_PARA)
        if constexpr (traits::isa686) {
            if (memory) {
#if defined(PC_CI_ONE_WINDOW)
                if (osize32) {
                    auto access = resolve_rmw<u32, false, AssumeHostMmu, !AssumeHostMmu>(d.ea_seg, d.ea_off);
                    if (access.raw) commit_rmw(access, access.value);
                } else {
                    auto access = resolve_rmw<u16, false, AssumeHostMmu, !AssumeHostMmu>(d.ea_seg, d.ea_off);
                    if (access.raw) commit_rmw(access, access.value);
                }
#else
                if (osize32) (void)resolve_rmw<u32, false, AssumeHostMmu, !AssumeHostMmu>(d.ea_seg, d.ea_off);
                else (void)resolve_rmw<u16, false, AssumeHostMmu, !AssumeHostMmu>(d.ea_seg, d.ea_off);
#endif
            }
        }
#endif
        d.cyc += 3;
        return;
    }
    if (osize32) {
        rmw_access<u32> access{};
        u32 dst;
        if constexpr (Form == rm_form::memory) {
            access = resolve_rmw<u32, false, AssumeHostMmu>(d.ea_seg, d.ea_off);
            dst = access.value;
        } else if constexpr (Form == rm_form::dynamic) {
            if (!d.ea_is_reg) {
                access = resolve_rmw<u32, false, AssumeHostMmu>(d.ea_seg, d.ea_off);
                dst = access.value;
            } else {
                dst = read_rm_form<u32, Form, false, AssumeHostMmu>();
            }
        } else {
            dst = read_rm_form<u32, Form, false, AssumeHostMmu>();
        }
        u32 src = *reg32[(d.modrm >> 3) & 7];
        u32 res;
        u32 old = dst;
        bool cf;
        if constexpr (Left) {
            cf = (dst >> (32 - count)) & 1;
            res = (dst << count) | (src >> (32 - count));
        } else {
            cf = (dst >> (count - 1)) & 1;
            res = (dst >> count) | (src << (32 - count));
        }
        if constexpr (Form == rm_form::memory) commit_rmw(access, res);
        else if constexpr (Form == rm_form::dynamic) {
            if (!d.ea_is_reg) commit_rmw(access, res);
            else write_rm_form<u32, Form, AssumeHostMmu>(res);
        } else write_rm_form<u32, Form, AssumeHostMmu>(res);
        regs.F.CF = cf;
        if (count == 1) regs.F.OF = ((res ^ old) >> 31) & 1;
        regs.F.AF = 1;
        szp32(res);
    } else {
        rmw_access<u16> access{};
        u16 dst;
        if constexpr (Form == rm_form::memory) {
            access = resolve_rmw<u16, false, AssumeHostMmu>(d.ea_seg, d.ea_off);
            dst = access.value;
        } else if constexpr (Form == rm_form::dynamic) {
            if (!d.ea_is_reg) {
                access = resolve_rmw<u16, false, AssumeHostMmu>(d.ea_seg, d.ea_off);
                dst = access.value;
            } else {
                dst = read_rm_form<u16, Form, false, AssumeHostMmu>();
            }
        } else {
            dst = read_rm_form<u16, Form, false, AssumeHostMmu>();
        }
        u16 src = *reg16[(d.modrm >> 3) & 7];
        u16 res;
        u16 old = dst;
        bool cf;
        if (count > 16) {
            // Intel leaves this range undefined. 386 and P5 hardware use src:src;
            // P6 repeats the destination around the source, dst:src:dst.
            const u16 outer = traits::dshift16_p6_wrap ? dst : src;
            u32 sh = count - 16;
            if constexpr (Left) {
                const u32 cat = (static_cast<u32>(src) << 16) | outer;
                cf = sh ? ((cat >> (32 - sh)) & 1) : (src & 1);
                res = (cat << sh) >> 16;
            } else {
                const u32 cat = (static_cast<u32>(outer) << 16) | src;
                cf = sh ? ((cat >> (sh - 1)) & 1) : ((src >> 15) & 1);
                res = (cat >> sh) & 0xFFFF;
            }
        } else if constexpr (Left) {
            u32 cat = (static_cast<u32>(dst) << 16) | src;
            cf = (cat >> (32 - count)) & 1;
            res = (cat << count) >> 16;
        } else {
            u32 cat = (static_cast<u32>(src) << 16) | dst;
            cf = (cat >> (count - 1)) & 1;
            res = (cat >> count) & 0xFFFF;
        }
        if constexpr (Form == rm_form::memory) commit_rmw(access, res);
        else if constexpr (Form == rm_form::dynamic) {
            if (!d.ea_is_reg) commit_rmw(access, res);
            else write_rm_form<u16, Form, AssumeHostMmu>(res);
        } else write_rm_form<u16, Form, AssumeHostMmu>(res);
        regs.F.CF = cf;
        if (count == 1) regs.F.OF = ((res ^ old) >> 15) & 1;
        regs.F.AF = 1;
        szp16(res);
    }
#if defined(PC_CI_RUNTIME_PROFILES)
    if (flag_profile) [[unlikely]]
        flag_profile->write(FP_ALL, flag_producer::shift);
#endif

    d.cyc += 3;
}
