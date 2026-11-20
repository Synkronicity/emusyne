// Included inside x86_native_jit<V> by native_jit.h.
// Inline admission predicates and the existing x87 helper emission path.


    // WAIT/FWAIT's overwhelmingly common path is only the architectural pending-exception test.
    // The exceptional arm still replays the untouched cell in the exact CI so fpu_error owns the
    // CPU-generation-specific #MF versus FERR#/IRQ13 delivery policy.
    static bool wait_inline_eligible(const cell_t &c) { return c.opcode == 0x9B; }

    static bool ordinary_flagop_inline_eligible(const cell_t &c) {
        switch (c.opcode) {
            case 0x9E: case 0x9F: // SAHF/LAHF
            case 0xF5: // CMC
            case 0xF8: case 0xF9: // CLC/STC
            case 0xFC: case 0xFD: // CLD/STD
                return true;
            default: return false;
        }
    }

    static bool flagop_inline_eligible(const cell_t &c, u8 cpl) {
        if (ordinary_flagop_inline_eligible(c)) return true;
        switch (c.opcode) {
            case 0xFA: // CLI: CPL0 (and real mode) is unconditionally permitted
                return cpl == 0;
            case 0xFB: // STI
                return true;
            default:
                return false;
        }
    }

    static bool pusha_popa_inline_eligible(const cell_t &c) {
        return c.opcode == 0x60 || c.opcode == 0x61;
    }

    // Nonwaiting status/control reads
    static bool x87_status_inline_eligible(const cell_t &c) {
        return (c.opcode == 0xDF && c.modrm == 0xE0) ||
            (c.opcode == 0xD9 && !c.ea.is_reg && ((c.modrm >> 3) & 7) == 7);
    }

    static bool emit_x87_fast(ectx &e, native_block *nb) {
        const cell_t &c = e.cell();
        const u8 op = c.opcode;
        if (!e.st->x87fast || op < 0xD8 || op > 0xDF) return false;
        const u8 m = c.modrm;
        const u8 rf = static_cast<u8>((m >> 3) & 7);
        // The two no_wait forms: no pending gate, they run even with an exception asserting.
        if (op == 0xDF && m == 0xE0) { // FNSTSW AX: AX = (sw & 0xC7FF) | (top << 11)
            e.req |= C::NSM_FPU_OK;
            e.e2(MIR_MOV, e.r(e.t0), e.m(MIR_T_U16, e.L->fsw, e.cpu));
            e.e3(MIR_AND, e.r(e.t0), e.r(e.t0), e.i(0xC7FF));
            if (e.x87_inline) {
                // A push decrements architectural TOP.
                e.e3(MIR_ADD, e.r(e.t2), e.r(e.need_vtop()), e.i(-e.xu));
                e.e3(MIR_AND, e.r(e.t2), e.r(e.t2), e.i(7));
            } else {
                e.e2(MIR_MOV, e.r(e.t2), e.m(MIR_T_U8, e.L->ftop, e.cpu));
            }
            e.e3(MIR_LSH, e.r(e.t2), e.r(e.t2), e.i(11));
            e.e3(MIR_OR, e.r(e.t0), e.r(e.t0), e.r(e.t2));
            e.set16(0, e.t0);
            e.st->x87fast_cells.fetch_add(1, std::memory_order_relaxed);
            return true;
        }
        if (op == 0xD9 && !c.ea.is_reg && rf == 7) { // FSTCW m16
            e.req |= C::NSM_FPU_OK;
            const u32 seg = ea_seg(c);
            e.stage_cyc_extra = 10;
            emit_ea(e, c);
            e.e2(MIR_MOV, e.r(e.ores), e.m(MIR_T_U16, e.L->fcw, e.cpu));
            mem_write(e, seg, e.tea, 2, e.ores, SK_CACHED);
            e.stage_cyc_extra = 0;
            e.st->x87fast_cells.fetch_add(1, std::memory_order_relaxed);
            return true;
        }
        u32 size;
        bool store;
        const u32 packed = x87_fast_kind(c, size, store);
        if (!packed) return false;
#ifdef PC_CI_NATIVE_CCALL_PROFILE
        const u32 helper_packed = packed |
            (static_cast<u32>(e.x87_fast_fallback_reason & 7) << 29);
#else
        const u32 helper_packed = packed;
#endif
        const void *const reg_helper = e.x87_note_mode == X87_NOTE_NONE
            ? reinterpret_cast<const void *>(&h_x87_reg<false>)
            : reinterpret_cast<const void *>(&h_x87_reg<true>);
        const void *const mem_helper = e.x87_note_mode == X87_NOTE_NONE
            ? reinterpret_cast<const void *>(&h_x87_mem<false>)
            : reinterpret_cast<const void *>(&h_x87_mem<true>);
        e.req |= C::NSM_FPU_OK;
        // Pending-#MF, sw.ES: deliver the error at this exact instruction boundary. Nothing has
        // executed yet.
        {
            MIR_label_t Lgo = e.lab();
            e.e2(MIR_MOV, e.r(e.t0), e.m(MIR_T_U16, e.L->fsw, e.cpu));
            e.e3(MIR_AND, e.r(e.t0), e.r(e.t0), e.i(0x80)); // SW_ES
            e.br(MIR_BEQ, Lgo, e.r(e.t0), e.i(0));
            emit_x87_ci_bail(e, nb);
            e.place(Lgo);
        }
        if ((packed & 0xFF) >= XK_MEM_FIRST) {
            const u32 seg = ea_seg(c);
            e.stage_cyc_extra = 10;
            emit_ea(e, c);
            e.e3(MIR_ADD, e.r(e.t2), e.r(e.veip), e.i(e.offs[e.k]));
            e.e3(MIR_LSH, e.r(e.t2), e.r(e.t2), e.i(32));
            e.e2(MIR_UEXT32, e.r(e.tcnt), e.r(e.tea));
            e.e3(MIR_OR, e.r(e.tcnt), e.r(e.tcnt), e.r(e.t2));
            if (!store) {
                mem_read(e, seg, e.tea, size, e.oa, SK_CACHED);
#if defined(PC_CI_NATIVE_X87_FLDCW_INLINE) && \
    defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
                if ((packed & 0xFF) == XK_FLDCW &&
                    e.st->x87precision == X87::core::NATIVE_FP32) {
                    emit_fldcw_inline(e, e.oa);
                } else
#endif
                {
                    MIR_reg_t helper_result = e.t0;
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
                    if ((packed & 0xFF) == XK_FLDCW) helper_result = e.ores;
#endif
                    e.call_rv3(mem_helper, e.p_x3, helper_result,
                               e.i(helper_packed), e.r(e.tcnt), e.r(e.oa));
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
                    if ((packed & 0xFF) == XK_FLDCW) {
                        MIR_label_t Lcontinue = e.lab();
                        e.br(MIR_BEQ, Lcontinue, e.r(helper_result), e.i(0));
                        emit_fldcw_conditional_boundary(e);
                        e.place(Lcontinue);
                    }
#endif
                }
                if ((packed & 0xFF) == XK_FLDCW) {
                    e.x87_host_control_clean = false;
                    e.sse_forget();
                }
            } else {
                // Validate the complete write destination BEFORE conversion can update SW/C1;
                // pop remains deferred until after the commit.
                mem_write_resolve(e, seg, e.tea, size);
                e.call_rv3(mem_helper, e.p_x3, e.ores, e.i(helper_packed),
                           e.r(e.tcnt), e.i(0));
                mem_write_commit(e, size, e.ores);
                if (packed & (1u << 14)) { // POP: tag[top]=empty; top=(top+1)&7
                    e.e2(MIR_MOV, e.r(e.t2), e.m(MIR_T_U8, e.L->ftop, e.cpu));
                    e.e3(MIR_ADD, e.r(e.t3), e.r(e.t2), e.r(e.cpu));
                    e.e2(MIR_MOV, e.r(e.t5), e.i(X87::TAG_empty));
                    e.e2(MIR_MOV, e.m(MIR_T_U8, e.L->ftag, e.t3), e.r(e.t5));
                    e.e2(MIR_MOV, e.r(e.t0), e.m(MIR_T_U8, e.L->fwide, e.cpu));
                    emit_x87_retire_width(e, e.t2, e.t0, e.t3);
                    e.e2(MIR_MOV, e.r(e.t3), e.i(1));
                    e.e3(MIR_LSH, e.r(e.t3), e.r(e.t3), e.r(e.t2));
                    e.e3(MIR_XOR, e.r(e.t3), e.r(e.t3), e.i(-1));
                    e.e3(MIR_AND, e.r(e.t0), e.r(e.t0), e.r(e.t3));
                    e.e2(MIR_MOV, e.m(MIR_T_U8, e.L->fwide, e.cpu), e.r(e.t0));
                    MIR_label_t Lwide_remains = e.lab();
                    e.br(MIR_BNE, Lwide_remains, e.r(e.t0), e.i(0));
                    e.e2(MIR_MOV, e.r(e.t3), e.m(MIR_T_I64, e.L->nsm, e.cpu));
                    e.e3(MIR_AND, e.r(e.t3), e.r(e.t3),
                         e.i(~static_cast<i64>(C::NSM_X87_NARROW)));
                    e.e3(MIR_OR, e.r(e.t3), e.r(e.t3), e.i(C::NSM_X87_WIDE));
                    e.e2(MIR_MOV, e.m(MIR_T_I64, e.L->nsm, e.cpu), e.r(e.t3));
                    e.place(Lwide_remains);
                    e.e3(MIR_ADD, e.r(e.t2), e.r(e.t2), e.i(1));
                    e.e3(MIR_AND, e.r(e.t2), e.r(e.t2), e.i(7));
                    e.e2(MIR_MOV, e.m(MIR_T_U8, e.L->ftop, e.cpu), e.r(e.t2));
                }
            }
            e.stage_cyc_extra = 0;
        } else {
            e.e3(MIR_ADD, e.r(e.t2), e.r(e.veip), e.i(e.offs[e.k]));
            e.call_rv2(reg_helper, e.p_r, e.t0, e.i(helper_packed), e.r(e.t2));
        }
        e.st->x87fast_cells.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
