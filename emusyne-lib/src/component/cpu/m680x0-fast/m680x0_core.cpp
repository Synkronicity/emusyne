#include "m680x0.h"
#include "helpers/serialize/serialize.h"

namespace M68x {

static const u32 clip32[5] = {0, 0xFF, 0xFFFF, 0, 0xFFFFFFFF};
static const u32 msb32[5] = {0, 0x80, 0x8000, 0, 0x80000000};
static i32 sgn32(u32 num, u32 sz) {
    switch (sz) { case 1: return static_cast<i8>(num); case 2: return static_cast<i16>(num); case 4: return static_cast<i32>(num); }
    return 0;
}

template<M68x_kinds cpukind>
u32 core<cpukind>::get_dr(u32 num, u32 sz) const { return regs.D[num] & clip32[sz]; }

template<M68x_kinds cpukind>
u32 core<cpukind>::get_ar(u32 num, u32 sz) const {
    u32 v = regs.A[num];
    switch (sz) { case 1: return static_cast<u32>(static_cast<i32>(static_cast<i8>(v))); case 2: return static_cast<u32>(static_cast<i32>(static_cast<i16>(v))); default: return v; }
}

template<M68x_kinds cpukind>
void core<cpukind>::set_dr(u32 num, u32 result, u32 sz) {
    switch (sz) {
        case 1: regs.D[num] = (regs.D[num] & 0xFFFFFF00) | (result & 0xFF); return;
        case 2: regs.D[num] = (regs.D[num] & 0xFFFF0000) | (result & 0xFFFF); return;
        default: regs.D[num] = result; return;
    }
}

template<M68x_kinds cpukind>
void core<cpukind>::set_ar(u32 num, u32 result, u32 sz) {
    switch (sz) {
        case 1: regs.A[num] = static_cast<u32>(static_cast<i32>(static_cast<i8>((result & 0xFF)))); return;
        case 2: regs.A[num] = static_cast<u32>(static_cast<i32>(static_cast<i16>(result & 0xFFFF))); return;
        default: regs.A[num] = result; return;
    }
}

template<M68x_kinds cpukind>
u32 core<cpukind>::get_r(const EA *ea, u32 sz) const {
    switch (ea->kind) {
        case AM_data_register_direct: return get_dr(ea->reg, sz);
        case AM_address_register_direct: return get_ar(ea->reg, sz);
        default: break;
    }
    switch (sz) { case 1: return ea->reg & 0xFF; case 2: return ea->reg & 0xFFFF; default: return ea->reg; }
}

template<M68x_kinds cpukind>
void core<cpukind>::set_r(const EA *ea, u32 val, u32 sz) {
    switch (ea->kind) {
        case AM_data_register_direct: regs.D[ea->reg] = clip32[sz] & val; return;
        case AM_address_register_direct: regs.A[ea->reg] = static_cast<u32>(sgn32(clip32[sz] & val, sz)); return;
        default: return;
    }
}

template<M68x_kinds cpukind>
u32 core<cpukind>::inc_SSP(u32 num) { u32 *r = regs.SR.S ? &regs.A[7] : &regs.ASP; *r += num; return *r; }
template<M68x_kinds cpukind>
u32 core<cpukind>::dec_SSP(u32 num) { u32 *r = regs.SR.S ? &regs.A[7] : &regs.ASP; *r -= num; return *r; }
template<M68x_kinds cpukind>
u32 core<cpukind>::get_SSP() const { return regs.SR.S ? regs.A[7] : regs.ASP; }
template<M68x_kinds cpukind>
void core<cpukind>::set_SSP(u32 to) { if (regs.SR.S) regs.A[7] = to; else regs.ASP = to; }
template<M68x_kinds cpukind>
void core<cpukind>::swap_ASP() { u32 x = regs.A[7]; regs.A[7] = regs.ASP; regs.ASP = x; }

template<M68x_kinds cpukind>
void core<cpukind>::set_SR(u32 val, u32 immediate_t) {
    u32 new_s = (val & 0x2000) >> 13;
    regs.SR.u = (regs.SR.u & 0xFFE0) | (val & 0x1F);
    if constexpr (cpukind >= M68K_M68020) {
        // 020/040 add two SR bits the 000/010 mask 0xA71F drops: T0 (bit 14),
        // trace-on-change-of-flow; M (bit 12), master/interrupt state.
        regs.SR.u = (regs.SR.u & ~0x5000u) | (val & 0x5000u);
    }
    if (new_s != regs.SR.S) swap_ASP();
    regs.SR.S = new_s;
    regs.SR.I = (val >> 8) & 7;
    regs.next_SR_T = (val >> 15) & 1;
    if (immediate_t || (regs.next_SR_T == 0)) regs.SR.T = regs.next_SR_T;
}
template<M68x_kinds cpukind>
u32 core<cpukind>::get_SR() const { return regs.SR.u; }

template<M68x_kinds cpukind>
bool core<cpukind>::am_in_group0_or_1() const { return state.current == S_exec; }

template<M68x_kinds cpukind>
u32 core<cpukind>::ADD(u32 op1, u32 op2, u32 sz, u32 extend) {
    u32 target = clip32[sz] & op1, source = clip32[sz] & op2;
    u32 result = target + source + (extend ? regs.SR.X : 0);
    u32 carries = target ^ source ^ result, overflow = (target ^ result) & (source ^ result);
    regs.SR.C = !!((carries ^ overflow) & msb32[sz]);
    regs.SR.V = !!(overflow & msb32[sz]);
    regs.SR.Z = !!((clip32[sz] & result) ? 0 : (extend ? regs.SR.Z : 1));
    regs.SR.N = sgn32(result, sz) < 0;
    regs.SR.X = regs.SR.C;
    return clip32[sz] & result;
}

template<M68x_kinds cpukind>
u32 core<cpukind>::SUB(u32 op1, u32 op2, u32 sz, u32 extend, u32 change_x) {
    u32 target = clip32[sz] & op2, source = clip32[sz] & op1;
    u32 result = target - source - (extend ? regs.SR.X : 0);
    u32 carries = target ^ source ^ result, overflow = (target ^ result) & (source ^ target);
    regs.SR.C = !!((carries ^ overflow) & msb32[sz]);
    regs.SR.V = !!(overflow & msb32[sz]);
    regs.SR.Z = !!((clip32[sz] & result) ? 0 : (extend ? regs.SR.Z : 1));
    regs.SR.N = sgn32(result, sz) < 0;
    if (change_x) regs.SR.X = regs.SR.C;
    return result & clip32[sz];
}

template<M68x_kinds cpukind>
u32 core<cpukind>::AND(u32 source, u32 target, u32 sz) {
    u32 result = source & target;
    regs.SR.C = regs.SR.V = 0; regs.SR.Z = (clip32[sz] & result) == 0; regs.SR.N = !!(result & msb32[sz]);
    return clip32[sz] & result;
}
template<M68x_kinds cpukind>
u32 core<cpukind>::OR(u32 source, u32 target, u32 sz) {
    u32 result = source | target;
    regs.SR.C = regs.SR.V = 0; regs.SR.Z = (clip32[sz] & result) == 0; regs.SR.N = sgn32(result, sz) < 0;
    return clip32[sz] & result;
}
template<M68x_kinds cpukind>
u32 core<cpukind>::EOR(u32 source, u32 target, u32 sz) {
    u32 result = (target ^ source) & clip32[sz];
    regs.SR.C = regs.SR.V = 0; regs.SR.Z = result == 0; regs.SR.N = !!(msb32[sz] & result);
    return result;
}
template<M68x_kinds cpukind>
u32 core<cpukind>::CMP(u32 source, u32 target, u32 sz) {
    u32 result = (target - source) & clip32[sz];
    u32 carries = target ^ source ^ result, overflow = (target ^ result) & (source ^ target);
    regs.SR.C = !!((carries ^ overflow) & msb32[sz]);
    regs.SR.V = !!(overflow & msb32[sz]);
    regs.SR.Z = (result & clip32[sz]) == 0; regs.SR.N = sgn32(result, sz) < 0;
    return result;
}

template<M68x_kinds cpukind>
u32 core<cpukind>::condition(u32 cc) const {
    switch (cc) {
        case 0: return 1; case 1: return 0;
        case 2: return !regs.SR.C && !regs.SR.Z; case 3: return regs.SR.C || regs.SR.Z;
        case 4: return !regs.SR.C; case 5: return regs.SR.C;
        case 6: return !regs.SR.Z; case 7: return regs.SR.Z;
        case 8: return !regs.SR.V; case 9: return regs.SR.V;
        case 10: return !regs.SR.N; case 11: return regs.SR.N;
        case 12: return regs.SR.N == regs.SR.V; case 13: return regs.SR.N != regs.SR.V;
        case 14: return regs.SR.N == regs.SR.V && !regs.SR.Z;
        default: return regs.SR.N != regs.SR.V || regs.SR.Z;
    }
}

template<M68x_kinds cpukind>
void core<cpukind>::sample_interrupts() {
    if (in_group0 | in_group12) return;
    if (state.nmi) {
        state.nmi = false;
        state.exception.interrupt.on_next_instruction = true;
        state.exception.interrupt.new_I = 7;
        return;
    }
    if ((pins.IPL == 0) || (pins.IPL <= regs.SR.I)) return;
    state.exception.interrupt.on_next_instruction = true;
    state.exception.interrupt.new_I = pins.IPL;
}

template<M68x_kinds cpukind>
core<cpukind>::core(bool megadrive_bug_in) : megadrive_bug(megadrive_bug_in) {
    build_uop_table();
    seq_table = megadrive_bug ? opcode_seq_bug : opcode_seq;
    uop_pc = SEQ_RESET;
}

template<M68x_kinds cpukind>
void core<cpukind>::reset() {
    set_SR((get_SR() & 0x1F) | 0x2700, 1);
    state.current = S_exec;
    state.nmi = false;
    state.exception.interrupt.on_next_instruction = false;
    in_group0 = in_group12 = halted = 0;
    uop_pc = SEQ_RESET;
}

template<M68x_kinds cpukind>
void core<cpukind>::setup_tracing(const jsm_debug_read_trace *strct, u64 *trace_cycle_pointer) {
    trace.strct.read_trace_m68k = strct->read_trace_m68k;
    trace.strct.ptr = strct->ptr;
    trace.strct.read_trace = strct->read_trace;
    trace.ok = 1;
    trace.cycles = trace_cycle_pointer;
}

template<M68x_kinds cpukind>
void core<cpukind>::register_iack_handler(void *ptr, iack_handler_f debug_off, iack_handler_f debug_on) {
    iack_handler &nh = iack_handlers.emplace_back();
    nh.ptr = ptr; nh.handler[0] = debug_off; nh.handler[1] = debug_on;
}

template<M68x_kinds cpukind>
void core<cpukind>::set_speed_mode(void *ptr,
                           u16 (*r16)(void *, u32, u8, u8, u8, u32 *),
                           u16 (*r16_debug)(void *, u32, u8, u8, u8, u32 *),
                           void (*w16)(void *, u32, u8, u8, u8, u16, u32 *),
                           void (*w16_debug)(void *, u32, u8, u8, u8, u16, u32 *),
                           u32 (*r32)(void *, u32, u8, u32 *),
                           u32 (*r32_debug)(void *, u32, u8, u32 *),
                           void (*w32)(void *, u32, u8, u32, u32 *),
                           void (*w32_debug)(void *, u32, u8, u32, u32 *)) {
    bus_ptr = ptr;
    read16 = r16; read16_debug = r16_debug;
    write16 = w16; write16_debug = w16_debug;
    read32 = r32; read32_debug = r32_debug;
    write32 = w32; write32_debug = w32_debug;
    mode = exec_mode::speed_68000;
}

template<M68x_kinds cpukind>
void core<cpukind>::set_interrupt_level(u32 val) {
    if ((pins.IPL < 7) && (val == 7)) state.nmi = true;
    pins.IPL = val;
}

template<M68x_kinds cpukind>
void core<cpukind>::trace_format() {}

#define S(x) Sadd(m_state, &x, sizeof(x))
#define L(x) Sload(m_state, &x, sizeof(x))
template<M68x_kinds cpukind>
void core<cpukind>::serialize(serialized_state &m_state) {
    regs.serialize(m_state); pins.serialize(m_state);
    S(ins_decoded); S(testing); S(opc); S(megadrive_bug); S(debug); S(state);
    S(last_decode); S(uop_pc); S(waits); S(pf_count); S(exc);
    S(in_group0); S(in_group12); S(halted);
    S(FP); S(FPCR); S(FPSR); S(FPIAR);
}
template<M68x_kinds cpukind>
void core<cpukind>::deserialize(serialized_state &m_state) {
    regs.deserialize(m_state); pins.deserialize(m_state);
    L(ins_decoded); L(testing); L(opc); L(megadrive_bug); L(debug); L(state);
    L(last_decode); L(uop_pc); L(waits); L(pf_count); L(exc);
    L(in_group0); L(in_group12); L(halted);
    L(FP); L(FPCR); L(FPSR); L(FPIAR);
    ins = &decoded[last_decode & 0xFFFF];
    seq_table = megadrive_bug ? opcode_seq_bug : opcode_seq;
}
#undef S
#undef L

void REGS::serialize(serialized_state &m_state) {
    Sadd(m_state, this, sizeof(*this));
}
void REGS::deserialize(serialized_state &m_state) {
    Sload(m_state, this, sizeof(*this));
}
void PINS::serialize(serialized_state &m_state) {
    Sadd(m_state, this, sizeof(*this));
}
void PINS::deserialize(serialized_state &m_state) {
    Sload(m_state, this, sizeof(*this));
}

}

namespace M68x {
template<M68x_kinds cpukind>
void core<cpukind>::pprint_ea(ins_t &m_ins, u32 opnum, jsm_string *outstr) const {
    EA *ea = &m_ins.ea[opnum];
    u32 kind = 0;
    if (opnum == 0) {
        switch (m_ins.operand_mode) {
            case OM_none:
            case OM_qimm:
                break;
            case OM_ea_r:
            case OM_ea:
            case OM_ea_ea:
                if (ea->kind == AM_data_register_direct) kind = 2;
                else if (ea->kind == AM_address_register_indirect) kind = 1;
                else kind = 3;
                break;
            case OM_r:
            case OM_r_ea:
            case OM_r_r:
                if (ea->kind == AM_data_register_direct)
                    kind = 2;
                else
                    kind = 1;
                break;
            case OM_qimm_qimm:
            case OM_qimm_r:
            case OM_qimm_ea:
                break;
            default:
                printf("\nFORGOT DISASM1 FOR OM %d", m_ins.operand_mode);
                break;
        }
    }
    else {
        switch (m_ins.operand_mode) {
            case OM_r:
            case OM_ea:
            case OM_none:
                break;
            case OM_r_r:
            case OM_ea_r:
            case OM_qimm_r:
                if (ea->kind == AM_data_register_direct)
                    kind = 2;
                else if (ea->kind == AM_address_register_direct)
                    kind = 1;
                else
                    assert(1 == 2);
                break;
            case OM_r_ea:
            case OM_qimm_ea:
            case OM_ea_ea:
                if (ea->kind == AM_data_register_direct) kind = 2;
                else if (ea->kind == AM_address_register_indirect) kind = 1;
                else kind = 3;
                break;
            case OM_qimm:
            case OM_qimm_qimm:
                break;
            default:
                printf("\nFORGOT DISASM2 FOR OM %d", m_ins.operand_mode);
                break;
        }
    }
    if (kind == 3) {
        switch (ea->kind) {
            case AM_address_register_indirect_with_predecrement:
            case AM_address_register_indirect:
            case AM_address_register_indirect_with_postincrement:
            case AM_address_register_indirect_with_displacement:
            case AM_address_register_indirect_with_index:
            case AM_address_register_direct:
                kind = 1;
                break;
            default:
                kind = 0;
                break;
        }
    }
    switch (kind) {
        case 0:
            break;
        case 1:
            if (outstr) outstr->sprintf("A%d:%08x", ea->reg, regs.A[ea->reg]);
            else dbg_printf("A%d:%08x", ea->reg, regs.A[ea->reg]);
            break;
        case 2:
            if (outstr) outstr->sprintf("D%d:%08x", ea->reg, regs.D[ea->reg]);
            else dbg_printf("D%d:%08x", ea->reg, regs.D[ea->reg]);
            break;
        nodefault
    }
    if ((kind != 0) && (opnum == 0)) {
        if (outstr) outstr->sprintf("  ");
        else dbg_printf("  ");
    }
}

template<M68x_kinds cpukind>
void core<cpukind>::disassemble_entry(disassembly_entry &entry)
{
    const u16 IR = trace.strct.read_trace_m68k(trace.strct.ptr, entry.addr, 1, 1) & 0xFFFF;
    entry.dasm.quickempty();
    entry.context.quickempty();
    ins_t &m_ins = decoded[IR];
    u32 mPC = entry.addr + 2;
    ctxt ct{};
    m_ins.disasm(m_ins, mPC, trace.strct, entry.dasm, ct);
    entry.ins_size_bytes = mPC - entry.addr;
    pprint_ea(m_ins, 0, &entry.context);
    pprint_ea(m_ins, 1, &entry.context);
}
}

namespace M68x {
template<M68x_kinds cpukind>
u32 core<cpukind>::ASL(u32 result, u32 shift, u32 sz)
{
    u32 carry = 0;
    u32 overflow = 0;
    for (u32 i = 0; i < shift; i++) {
        carry = !!(result & msb32[sz]);
        u32 before = result;
        result <<= 1;
        overflow |= before ^ result;
    }

    regs.SR.C = carry;
    regs.SR.V = sgn32(overflow, sz) < 0;
    regs.SR.Z = (clip32[sz] & result) == 0;
    regs.SR.N = !!(msb32[sz] & result);
    if (shift > 0) regs.SR.X = regs.SR.C;

    return clip32[sz] & result;
}

template<M68x_kinds cpukind>
u32 core<cpukind>::ASR(u32 result, u32 shift, u32 sz)
{
    u32 carry = 0;
    u32 overflow = 0;
    for (u32 i = 0; i < shift; i++) {
        carry = result & 1;
        u32 before = result;
        result = sgn32(result, sz) >> 1;
        overflow |= before ^ result;
    }

    regs.SR.C = carry;
    regs.SR.V = sgn32(overflow, sz) < 0;
    regs.SR.Z = (clip32[sz] & result) == 0;
    regs.SR.N = !!(msb32[sz] & result);
    if (shift > 0) regs.SR.X = regs.SR.C;

    return clip32[sz] & result;
}

template<M68x_kinds cpukind>
u32 core<cpukind>::LSL(u32 result, u32 shift, u32 sz)
{
    u32 carry = 0;
    for (u32 i = 0; i < shift; i++) {
        carry = !!(result & msb32[sz]);
        result <<= 1;
    }

    regs.SR.C = carry;
    regs.SR.V = 0;
    regs.SR.Z = (clip32[sz] & result) == 0;
    regs.SR.N = !!(msb32[sz] & result);
    if (shift > 0) regs.SR.X = regs.SR.C;

    return clip32[sz] & result;
}

template<M68x_kinds cpukind>
u32 core<cpukind>::LSR(u32 result, u32 shift, u32 sz)
{
    u32 carry = 0;
    result &= clip32[sz];
    for (u32 i = 0; i < shift; i++) {
        carry = result & 1;
        result >>= 1;
    }

    regs.SR.C = carry;
    regs.SR.V = 0;
    regs.SR.Z = (clip32[sz] & result) == 0;
    regs.SR.N = !!(msb32[sz] & result);
    if (shift > 0) regs.SR.X = regs.SR.C;

    return clip32[sz] & result;
}

template<M68x_kinds cpukind>
u32 core<cpukind>::ROL(u32 result, u32 shift, u32 sz)
{
    u32 carry = 0;
    for (u32 i = 0; i < shift; i++) {
        carry = !!(result & msb32[sz]);
        result = (result << 1) | carry;
    }

    regs.SR.C = carry;
    regs.SR.V = 0;
    regs.SR.Z = (clip32[sz] & result) == 0;
    regs.SR.N = !!(msb32[sz] & result);

    return clip32[sz] & result;
}

template<M68x_kinds cpukind>
u32 core<cpukind>::ROR(u32 result, u32 shift, u32 sz)
{
    u32 carry = 0;
    for (u32 i = 0; i < shift; i++) {
        carry = result & 1;
        result >>= 1;
        if (carry) result |= msb32[sz];
        else result &= ~msb32[sz];
    }

    regs.SR.C = carry;
    regs.SR.V = 0;
    regs.SR.Z = (clip32[sz] & result) == 0;
    regs.SR.N = !!(msb32[sz] & result);

    return clip32[sz] & result;
}

template<M68x_kinds cpukind>
u32 core<cpukind>::ROXL(u32 result, u32 shift, u32 sz)
{
    u32 carry = regs.SR.X;
    for (u32 i = 0; i < shift; i++) {
        u32 extend = carry;
        carry = !!(result & msb32[sz]);
        result = result << 1 | extend;
    }

    regs.SR.C = regs.SR.X = carry;
    regs.SR.V = 0;
    regs.SR.Z = (clip32[sz] & result) == 0;
    regs.SR.N = !!(msb32[sz] & result);

    return clip32[sz] & result;
}

template<M68x_kinds cpukind>
u32 core<cpukind>::ROXR(u32 result, u32 shift, u32 sz)
{
    u32 carry = regs.SR.X;
    for (u32 i = 0; i < shift; i++) {
        u32 extend = carry;
        carry = result & 1;
        result >>= 1;
        if (extend) result |= msb32[sz];
        else result &= ~msb32[sz];
    }

    regs.SR.C = regs.SR.X = carry;
    regs.SR.V = 0;
    regs.SR.Z = (clip32[sz] & result) == 0;
    regs.SR.N = !!(msb32[sz] & result);

    return clip32[sz] & result;
}

}

namespace M68x {
template struct core<M68K_M68000>;
template struct core<M68K_M68010>;
template struct core<M68K_M68020>;
template struct core<M68K_M68040>;
}
