void core::trace_format(ins_t *ins) {
    bool do_dbglog = false;
    if (dbg.dvptr) {
        do_dbglog = dbg.dvptr->ids_enabled[dbg.dv_id];
    }
    if (do_dbglog) {
        trace.str.quickempty();
        dbglog_view *dv = dbg.dvptr;
        dv->add_printf(dbg.dv_id, *trace.cycles, DBGLS_TRACE, "%08x  %s", regs.PC, disassembled[SH4_decoded_index][ins->opcode]);
        bool spaces_needed = false;
        if (ins->Rn < 16) {
            spaces_needed = true;
            trace.str.sprintf("R%02d:%08x", ins->Rn, regs.R[ins->Rn]);
        }
        if (ins->Rm < 16) {
            if (spaces_needed) trace.str.sprintf("  ");
            spaces_needed = true;
            trace.str.sprintf("R%02d:%08x", ins->Rm, regs.R[ins->Rm]);
        }
        if (spaces_needed) trace.str.sprintf("  ");
        trace.str.sprintf("IMASK:%x  HIGHEST:%x  T:%d", regs.SR.IMASK, interrupt_highest_priority, regs.SR.T);
        dv->extra_printf("%s", trace.str.ptr);
    }
}

void core::pprint(ins_t *ins, bool last_traces)
{
    u32 had_any = 0;
    i32 last_n = -1;
    i32 last_m = -1;
    if (!last_traces)
        dbg_seek_in_line(45);
    else
        dbg_LT_seek_in_line(45);
    if (ins->Rn < 16) {
        if (!last_traces)
            dbg_printf("R%d:%08x", ins->Rn, regs.R[ins->Rn]);
        else
            dbg_LT_printf("R%d:%08x", ins->Rn, regs.R[ins->Rn]);

        had_any = 1;
        last_n = static_cast<i32>(ins->Rn);
    }
    if (ins->Rm < 16) {
        if (had_any) {
            if (!last_traces)
                dbg_printf(" ");
            else
                dbg_LT_printf(" ");
        }
        had_any = 1;
        if (!last_traces)
            dbg_printf("R%d:%08x", ins->Rm, regs.R[ins->Rm]);
        else
            dbg_LT_printf("R%d:%08x", ins->Rm, regs.R[ins->Rm]);
        last_m = static_cast<i32>(ins->Rm);
    }
    if ((pp_last_m != -1) && (pp_last_m != ins->Rm) && (pp_last_m != ins->Rn)) {
        if (had_any) {
            if (!last_traces)
                dbg_printf(" ");
            else
                dbg_LT_printf(" ");
        }
        had_any = 1;
        if (!last_traces)
            dbg_printf("R%d:%08x", pp_last_m, regs.R[pp_last_m]);
        else
            dbg_LT_printf("R%d:%08x", pp_last_m, regs.R[pp_last_m]);
    }
    if ((pp_last_n != -1) && (pp_last_n != ins->Rm) && (pp_last_n != ins->Rn)) {
        if (had_any) {
            if (!last_traces)
                dbg_printf(" ");
            else
                dbg_LT_printf(" ");
        }
        had_any = 1;
        if (!last_traces)
            dbg_printf("R%d:%08x", pp_last_n, regs.R[pp_last_n]);
        else
            dbg_LT_printf("R%d:%08x", pp_last_n, regs.R[pp_last_n]);
    }
    if ((ins->Rn != 0) && (ins->Rm != 0) && (pp_last_m != 0) && (pp_last_n != 0)) {
        if (had_any) {
            if (!last_traces)
                dbg_printf(" ");
            else
                dbg_LT_printf(" ");
        }
        if (!last_traces)
            dbg_printf(" R0:%08x", regs.R[0]);
        else
            dbg_LT_printf("R0:%08x", regs.R[0]);
    }

    if (!last_traces)
        dbg_printf(" IMASK:%x HIGHEST:%x T:%d", regs.SR.IMASK, interrupt_highest_priority, regs.SR.T);
    else
        dbg_LT_printf(" IMASK:%x HIGHEST:%x T:%d", regs.SR.IMASK, interrupt_highest_priority, regs.SR.T);


    pp_last_m = last_m;
    pp_last_n = last_n;
}

void core::lycoder_print(u32 opcode)
{
    if (::dbg.do_debug)
        dbg_printf("\n%08x %04x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x",
                   regs.PC, opcode,
                   regs.R[0], regs.R[1], regs.R[2],
                   regs.R[3], regs.R[4], regs.R[5],
                   regs.R[6], regs.R[7], regs.R[8],
                   regs.R[9], regs.R[10], regs.R[11],
                   regs.R[12], regs.R[13], regs.R[14],
                   regs.R[15], regs.SR_get(), regs.FPSCR_get());
}

void core::console_add(u32 val, u8 sz)
{
    auto add_char = [this](u8 ch) {
        if (ch == '\r') {
            return;
        }

        if (ch == '\n' || (console.cur - console.ptr) >= (console.allocated_len - 1)) {
            printf("\n(CONSOLE) %s", console.ptr);
            console.quickempty();
        }
        else {
            console.sprintf("%c", ch);
        }
    };

    if (sz == 1) {
        add_char(val & 0xFF);
    }
    else if (sz == 2) {
        add_char(val & 0xFF);
        add_char((val >> 8) & 0xFF);
    }
    else if (sz == 4) {
        add_char(val & 0xFF);
        add_char((val >> 8) & 0xFF);
        add_char((val >> 16) & 0xFF);
        add_char((val >> 24) & 0xFF);
    }
}
