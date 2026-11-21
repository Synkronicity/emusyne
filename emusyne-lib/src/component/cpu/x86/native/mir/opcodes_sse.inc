    static MIR_reg_t sse_reg(ectx &e, const char *, u32 = 0, MIR_type_t type = MIR_T_I64) {
        return e.temp(type);
    }

    static MIR_reg_t sse_address(ectx &e, const cell_t &c, const char *name = "address") {
        emit_ea(e, c);
        if (!c.asize32) e.e2(MIR_UEXT16, e.r(e.tea), e.r(e.tea));
        const auto address = sse_reg(e, name);
#if X86_JIT_X64_PIN
        e.e2(MIR_UEXT32, e.r(address), e.r(e.tea));
#else
        e.e2(MIR_MOV, e.r(address), e.r(e.tea));
#endif
        return address;
    }

    static MIR_reg_t sse_piece(ectx &e, MIR_reg_t address, u32 offset) {
#if X86_JIT_X64_PIN
        e.e3(MIR_ADD, e.r(e.tpiece), e.r(address), e.i(offset));
        return e.tpiece;
#else
        e.e3(MIR_ADDS, e.r(e.tea), e.r(address), e.i(offset));
        return e.tea;
#endif
    }

    static void sse_gate(ectx &e, MIR_label_t bad) {
        e.req |= C::NSM_FPU_OK | C::NSM_CS32;
        // CR4.OSFXSR
        if (e.sse_cr4_checked) return;
        e.e2(MIR_MOV, e.r(e.t0), e.m(MIR_T_U32, e.L->cr4, e.cpu));
        e.e3(MIR_AND, e.r(e.t0), e.r(e.t0), e.i(1u << 9));
        e.br(MIR_BEQ, bad, e.r(e.t0), e.i(0));
        e.sse_cr4_checked = true;
    }

    static void sse_alignment(ectx &e, const cell_t &c, MIR_reg_t address,
                              u32 mask, MIR_label_t bad) {
        // Alignment is architectural, after segment-base addition.
        if (e.snap & (C::NSM_FLAT0 << ea_seg(c))) {
            e.req |= C::NSM_FLAT0 << ea_seg(c);
            e.e3(MIR_AND, e.r(e.t0), e.r(address), e.i(mask));
        } else {
            e.e2(MIR_MOV, e.r(e.t0), e.m(MIR_T_U32, e.L->segd + ea_seg(c) * e.L->segd_stride + e.L->sg_base, e.cpu));
            e.e3(MIR_ADD, e.r(e.t0), e.r(e.t0), e.r(address));
            e.e3(MIR_AND, e.r(e.t0), e.r(e.t0), e.i(mask));
        }
        e.br(MIR_BNE, bad, e.r(e.t0), e.i(0));
    }

    static std::array<MIR_reg_t, 4> sse_load_bank(ectx &e, u32 index, const char *name) {
        std::array<MIR_reg_t, 4> value{};
        for (u32 n = 0; n < 4; ++n) {
            value[n] = sse_reg(e, name, n);
            sse_lane_bits(e, value[n], index, n);
        }
        return value;
    }

    static std::array<MIR_reg_t, 4> sse_read(ectx &e, const cell_t &c, u32 bytes,
                                           MIR_label_t bad, bool aligned = true) {
        if (c.ea.is_reg) return sse_load_bank(e, c.modrm & 7, "source");
        const auto address = sse_address(e, c);
        if (bytes == 16 && aligned) sse_alignment(e, c, address, 15, bad);
        std::array<MIR_reg_t, 4> value{};
        for (u32 n = 0; n < 4; ++n) {
            value[n] = sse_reg(e, "source", n);
            if (n * 4 < bytes) {
                mem_read(e, ea_seg(c), sse_piece(e, address, n * 4), 4, value[n], SK_CACHED);
            } else e.e2(MIR_MOV, e.r(value[n]), e.i(0));
        }
        return value;
    }

    static void sse_store_bank(ectx &e, u32 index, const std::array<MIR_reg_t, 4> &value,
                               u32 count = 4, u32 start = 0) {
#if defined(__aarch64__)
        index &= 7;
        const auto merged = v128_temp(e, "lanes");
        if (count == 4) vop(e, MIR_VZERO, merged);
        else vop(e, MIR_VMOV, merged, xmm_read(e, index));
        for (u32 n = start; n < start + count; ++n)
            e.put(MIR_new_insn(e.mc, MIR_VINS32, e.r(merged), e.r(merged), e.r(value[n]), e.i(n)));
        xmm_write(e, index, merged);
#else
        for (u32 n = start; n < start + count; ++n)
            e.e2(MIR_MOV, e.m(MIR_T_U32, e.L->xmm + index * 16 + n * 4, e.cpu), e.r(value[n]));
        e.xmm_bank_written = true;
#endif
    }

    static void sse_write(ectx &e, const cell_t &c, const std::array<MIR_reg_t, 4> &value,
                          u32 bytes, MIR_label_t bad, bool aligned = false) {
        const auto address = sse_address(e, c);
        if (aligned) sse_alignment(e, c, address, 15, bad);
        for (u32 n = 0; bytes > 8 && n < bytes; n += 8)
            mem_write_resolve(e, ea_seg(c), sse_piece(e, address, n), 8);
        for (u32 n = 0; n < bytes; n += 8) {
            const u32 size = bytes == 4 ? 4 : 8;
            const auto piece = sse_reg(e, "store", n);
            e.e2(MIR_MOV, e.r(piece), e.r(value[n / 4]));
            if (size == 8) {
                e.e3(MIR_LSH, e.r(e.t0), e.r(value[n / 4 + 1]), e.i(32));
                e.e3(MIR_OR, e.r(piece), e.r(piece), e.r(e.t0));
            }
            mem_write(e, ea_seg(c), sse_piece(e, address, n), size, piece, SK_CACHED);
        }
    }

    static void emit_sse_moves(ectx &e, const cell_t &c) {
        const u8 op = c.opcode2;
        const u32 reg = (c.modrm >> 3) & 7, rm = c.modrm & 7;
        const bool scalar = c.rep == 0xf3;
        MIR_label_t bad = e.lab(), done = e.lab();
        // 66/F2 are SSE2 encodings, not Katmai.
        if (!c.osize32 || c.rep == 0xf2 || c.has_lock) {
            emit_indexed_ci_bail(e, e.nb, e.k); return;
        }
        if (op == 0x18) {
            if (scalar || c.ea.is_reg || reg > 3) emit_indexed_ci_bail(e, e.nb, e.k);
            return; // PREFETCH is a non-faulting hint
        }
        if (op == 0xae && c.modrm == 0xf8 && !scalar) {
            e.put(MIR_new_insn(e.mc, MIR_SFENCE));
            return; // SFENCE has no x87/XMM state gate.
        }
        sse_gate(e, bad);
        if (op == 0xae) {
            if (scalar || c.ea.is_reg || (reg != 2 && reg != 3)) {
                e.jmp(bad); goto finish;
            }
            const auto address = sse_address(e, c), value = sse_reg(e, "mxcsr");
            if (reg == 2) {
                mem_read(e, ea_seg(c), address, 4, value, SK_CACHED);
                e.e3(MIR_AND, e.r(e.t0), e.r(value), e.i(~u64{0xffbf}));
                e.br(MIR_BNE, bad, e.r(e.t0), e.i(0));
                e.e2(MIR_MOV, e.m(MIR_T_U32, e.L->mxcsr, e.cpu), e.r(value));
                if (e.st->sse_fast)
                    e.call_direct_rv0(reinterpret_cast<const void *>(&h_mxcsr_drop_host_status), e.t0);
                e.sse_forget();
            } else {
                if (e.st->sse_fast)
                    e.call_direct_rv0(reinterpret_cast<const void *>(&h_mxcsr_take_host_status), e.t0);
                e.e2(MIR_MOV, e.r(value), e.m(MIR_T_U32, e.L->mxcsr, e.cpu));
                mem_write(e, ea_seg(c), address, 4, value, SK_CACHED);
            }
        } else if (op == 0x10 || op == 0x28) {
            if (op == 0x28 && scalar) { e.jmp(bad); goto finish; }
            const auto src = sse_read(e, c, scalar ? 4 : 16, bad, op == 0x28);
            sse_store_bank(e, reg, src, scalar && c.ea.is_reg ? 1 : 4);
        } else if (op == 0x11 || op == 0x29 || op == 0x2b) {
            if ((scalar && op != 0x11) || (op == 0x2b && c.ea.is_reg)) {
                e.jmp(bad); goto finish;
            }
            const auto src = sse_load_bank(e, reg, "lhs");
            if (c.ea.is_reg) sse_store_bank(e, rm, src, scalar ? 1 : 4);
            else sse_write(e, c, src, scalar ? 4 : 16, bad, op != 0x11);
        } else if (op == 0x12 || op == 0x16) {
            if (scalar) { e.jmp(bad); goto finish; }
            const auto src = sse_read(e, c, 8, bad);
            auto dst = sse_load_bank(e, reg, "lhs");
            const u32 from = c.ea.is_reg && op == 0x12 ? 2 : 0, to = op == 0x12 ? 0 : 2;
            dst[to] = src[from]; dst[to + 1] = src[from + 1];
            sse_store_bank(e, reg, dst, 2, to);
        } else if (op == 0x13 || op == 0x17) {
            if (scalar || c.ea.is_reg) { e.jmp(bad); goto finish; }
            auto src = sse_load_bank(e, reg, "lhs");
            if (op == 0x17) { src[0] = src[2]; src[1] = src[3]; }
            sse_write(e, c, src, 8, bad);
        } else if (op == 0x50) {
            if (scalar || !c.ea.is_reg) { e.jmp(bad); goto finish; }
            const auto src = sse_load_bank(e, rm, "source");
            const auto result = sse_reg(e, "result");
            e.e2(MIR_MOV, e.r(result), e.i(0));
            for (u32 n = 0; n < 4; ++n) {
                e.e3(MIR_URSH, e.r(e.t0), e.r(src[n]), e.i(31));
                e.e3(MIR_LSH, e.r(e.t0), e.r(e.t0), e.i(n));
                e.e3(MIR_OR, e.r(result), e.r(result), e.r(e.t0));
            }
            e.set32(reg, result);
        } else {
            if (scalar) { e.jmp(bad); goto finish; }
            const auto src = sse_read(e, c, 16, bad), lhs = sse_load_bank(e, reg, "lhs");
            auto dst = lhs;
            if (op == 0x14 || op == 0x15) {
                const u32 n = op == 0x14 ? 0 : 2;
                dst = {lhs[n], src[n], lhs[n + 1], src[n + 1]};
            } else if (op == 0xc6) {
                const u32 order = c.immediate0;
                dst = {lhs[order & 3], lhs[(order >> 2) & 3], src[(order >> 4) & 3], src[(order >> 6) & 3]};
            } else {
                for (u32 n = 0; n < 4; ++n) {
                    dst[n] = sse_reg(e, "result", n);
                    if (op == 0x55) e.e3(MIR_XOR, e.r(dst[n]), e.r(lhs[n]), e.i(-1));
                    const auto code = op == 0x54 || op == 0x55 ? MIR_AND : op == 0x56 ? MIR_OR : MIR_XOR;
                    e.e3(code, e.r(dst[n]), e.r(op == 0x55 ? dst[n] : lhs[n]), e.r(src[n]));
                }
            }
            sse_store_bank(e, reg, dst);
        }
        e.jmp(done);
    finish:
        e.place(bad); emit_indexed_ci_bail(e, e.nb, e.k);
        e.place(done);
    }

#include "opcodes_sse_fp.inc"

#include "opcodes_sse_v128.inc"

#include "opcodes_fxstate.inc"
