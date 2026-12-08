#include "dsp56300.h"
#include "jit.h"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <set>
#include <tuple>

// Every data-ALU operation runs on the 56-bit accumulator, or in Sixteen-bit Arithmetic mode
// (SR.SA) the 40-bit concatenation EXT:MSP[47:32]:LSP[23:8] (3.4.2).
namespace DSP56300 {
namespace {
using op = instruction::op;
using fault = core::fault;
// SR (EMR:MR:CCR)
constexpr u32 sr_c = 1u << 0, sr_v = 1u << 1, sr_z = 1u << 2, sr_n = 1u << 3, sr_u = 1u << 4, sr_e = 1u << 5, sr_l = 1u << 6, sr_s = 1u << 7;
constexpr u32 sr_i = 3u << 8, sr_s0 = 1u << 10, sr_s1 = 1u << 11, sr_sc = 1u << 13, sr_dm = 1u << 14, sr_lf = 1u << 15, sr_fv = 1u << 16;
constexpr u32 sr_sa = 1u << 17, sr_ce = 1u << 19, sr_sm = 1u << 20, sr_rm = 1u << 21;
constexpr u32 sr_writable = 0xfbefff; // bits 18 and 12 are reserved and read as zero
// OMR
constexpr u32 omr_xys = 1u << 16, omr_eun = 1u << 17, omr_eov = 1u << 18, omr_wrp = 1u << 19, omr_sen = 1u << 20;
constexpr u32 omr_writable = 0xffffdf;
// Exceptions an instruction can raise, in priority order (table 2-6), each bit n vectoring to
// VBA + 2 + 2n (table 2-2): stack error $02, illegal instruction $04, debug $06, trap $08.
constexpr u8 exc_stack = 1, exc_illegal = 2, exc_trap = 8;
// Six-bit register codes (table 12-14).
enum : u32 { r_x0 = 4, r_x1 = 5, r_y0 = 6, r_y1 = 7, r_a0 = 8, r_b0 = 9, r_a2 = 10, r_b2 = 11, r_a1 = 12, r_b1 = 13, r_a = 14, r_b = 15,
            r_r0 = 16, r_n0 = 24, r_m0 = 32, r_ep = 42, r_vba = 48, r_sc = 49, r_sz = 56, r_sr = 57, r_omr = 58, r_sp = 59,
            r_ssh = 60, r_ssl = 61, r_la = 62, r_lc = 63 };
constexpr u64 mask56 = (1ull << 56) - 1;
constexpr i64 sext(u64 value, u32 width) {
    const u64 masked = width >= 64 ? value : value & ((1ull << width) - 1);
    const u64 sign = 1ull << (width - 1);
    return static_cast<i64>((masked ^ sign) - sign);
}

u32 bitrev24(u32 v) {
    u32 r = 0;
    for (u32 n = 0; n < 24; ++n) if (v & (1u << n)) r |= 1u << (23 - n);
    return r;
}

constexpr u32 jj_index[4]{0, 2, 1, 3}; // JJ/qq: X0, Y0, X1, Y1
constexpr u32 qq_n_index[4]{3, 0, 2, 1}; // MPY S,#n QQ: Y1, X0, Y0, X1
// QQQQ (table 12-16): the S1,S2 pairs of the su/uu and DMAC multiplies; QQQ is its first half.
constexpr u8 qqqq_pairs[16][2]{{0, 0}, {2, 2}, {1, 0}, {3, 2}, {0, 3}, {2, 0}, {1, 2}, {3, 1},
                               {1, 1}, {3, 3}, {0, 1}, {2, 3}, {3, 0}, {0, 2}, {2, 1}, {1, 3}};

struct engine {
    core &dsp;
    core::execution &cpu;
    bool vector_mode;
    fault why{fault::none};
    engine(core &owner, core::execution &state) : dsp(owner), cpu(state), vector_mode(state.vector_left != 0) {}
    bool fail(fault reason) {
        if (why == fault::none) why = reason;
        return false;
    }

    u32 scaling() const { // 0 none, 1 down, 2 up
        const u32 s = (cpu.sr >> 10) & 3;
        return s == 3 ? 0 : s;
    }

    bool sixteen() const { return cpu.sr & sr_sa; }
    bool compat() const { return cpu.sr & sr_sc; }
    u32 width() const { return sixteen() ? 40 : 56; }
    u32 part() const { return sixteen() ? 16 : 24; }
    u64 width_mask() const { return (1ull << width()) - 1; }
    u32 part_mask() const { return (1u << part()) - 1; }
    // Sixteen-bit Compatibility mode (SR.SC) moves program-controller and AGU registers as 16 bits.
    u32 address_mask() const { return compat() ? 0xffff : 0xffffff; }

    // condition codes (table 12-18)
    bool condition(u32 cccc) const {
        const bool C = cpu.sr & sr_c, V = cpu.sr & sr_v, Z = cpu.sr & sr_z, N = cpu.sr & sr_n, U = cpu.sr & sr_u, E = cpu.sr & sr_e, L = cpu.sr & sr_l;
        switch (cccc & 15) {
            case 0x0: return !C;
            case 0x8: return C;
            case 0x1: return N == V;
            case 0x9: return N != V;
            case 0x2: return !Z;
            case 0xa: return Z;
            case 0x3: return !N;
            case 0xb: return N;
            case 0x4: return !(Z || (!U && !E));
            case 0xc: return Z || (!U && !E);
            case 0x5: return !E;
            case 0xd: return E;
            case 0x6: return !L;
            case 0xe: return L;
            case 0x7: return !(Z || N != V);
            default: return Z || N != V;
        }
    }

    bool condition_holds(u32 cccc) const { return cccc >= 16 || condition(cccc); }

    i64 acc_value(u32 accumulator) const {
        const u64 a = cpu.accumulator[accumulator & 1];
        if (!sixteen()) return sext(a, 56);
        return sext((((a >> 48) & 0xff) << 32) | (((a >> 32) & 0xffff) << 16) | ((a >> 8) & 0xffff), 40);
    }

    u64 acc_image(i64 v) const {
        const u64 u = static_cast<u64>(v);
        if (!sixteen()) return u & mask56;
        return (((u >> 32) & 0xff) << 48) | (((u >> 16) & 0xffff) << 32) | ((u & 0xffff) << 8);
    }

    void set_acc(u32 accumulator, i64 v) { cpu.accumulator[accumulator & 1] = acc_image(v); }
    // A 24-bit data-ALU register as an operand: sign-extended with a zero LSP. In SA mode its
    // 16-bit datum is bits 23-8 and the low eight bits are ignored.
    i64 register_word(u32 r) const {
        return sixteen() ? sext((r >> 8) & 0xffff, 16) << 16 : sext(r, 24) << 24;
    }

    // A bus word (immediate data): 16-bit data is right-aligned on the bus in SA mode.
    i64 bus_word(u32 v) const {
        return sixteen() ? sext(v & 0xffff, 16) << 16 : sext(v, 24) << 24;
    }

    i64 long_word(u32 high, u32 low) const {
        if (!sixteen()) return sext((static_cast<u64>(high & 0xffffff) << 24) | (low & 0xffffff), 48);
        return sext((static_cast<u64>((high >> 8) & 0xffff) << 16) | ((low >> 8) & 0xffff), 32);
    }

    // The MSP logical operations work on: bits 47-24, or 47-32 in SA mode.
    u32 msp(u32 accumulator) const {
        const u64 a = cpu.accumulator[accumulator & 1];
        return sixteen() ? static_cast<u32>((a >> 32) & 0xffff) : static_cast<u32>((a >> 24) & 0xffffff);
    }

    void set_msp(u32 accumulator, u32 v) {
        u64 &a = cpu.accumulator[accumulator & 1];
        if (sixteen()) a = (a & ~(0xffffull << 32)) | (static_cast<u64>(v & 0xffff) << 32);
        else a = (a & ~(0xffffffull << 24)) | (static_cast<u64>(v & 0xffffff) << 24);
    }

    u32 logic_source(u32 r) const { return sixteen() ? (r >> 8) & 0xffff : r & 0xffffff; }
    i64 multiplicand(u32 r, bool is_unsigned) const {
        if (!sixteen()) return is_unsigned ? static_cast<i64>(r & 0xffffff) : sext(r, 24);
        const u32 v = (r >> 8) & 0xffff;
        return is_unsigned ? static_cast<i64>(v) : sext(v, 16);
    }

    static bool bit(i64 v, u32 n) { return (static_cast<u64>(v) >> n) & 1; }
    // E: the signed integer portion is in use, i.e. bits W-1 down to W-9 (W-8 scaling down, W-10
    // scaling up) are not all equal. U: the two bits below it are equal.
    u32 integer_low() const {
        const u32 w = width();
        return scaling() == 1 ? w - 8 : scaling() == 2 ? w - 10 : w - 9;
    }

    bool extension_in_use(i64 v) const {
        const u32 w = width(), low = integer_low();
        const u64 field = (static_cast<u64>(v) & width_mask()) >> low, all = (1ull << (w - low)) - 1;
        return field != 0 && field != all;
    }

    bool unnormalized(i64 v) const {
        const u32 high = integer_low();
        return bit(v, high) == bit(v, high - 1);
    }
    struct sum { i64 value; bool carry, overflow; };
    sum add(i64 a, i64 b, u32 carry_in) const {
        const u32 w = width();
        const u64 m = width_mask();
        const u64 raw = (static_cast<u64>(a) & m) + (static_cast<u64>(b) & m) + carry_in;
        const i64 wrapped = sext(raw, w);
        return {wrapped, static_cast<bool>((raw >> w) & 1), wrapped != a + b + static_cast<i64>(carry_in)};
    }

    sum subtract(i64 a, i64 b, u32 borrow_in) const {
        const u32 w = width();
        const u64 m = width_mask();
        const u64 ua = static_cast<u64>(a) & m, ub = static_cast<u64>(b) & m;
        const i64 wrapped = sext(ua - ub - borrow_in, w);
        return {wrapped, ua < ub + borrow_in, wrapped != a - b - static_cast<i64>(borrow_in)};
    }

    // V: L latches it.
    void standard_flags(i64 v, bool overflow, i32 carry = -1) {
        u32 flags = 0;
        if (extension_in_use(v)) flags |= sr_e;
        if (unnormalized(v)) flags |= sr_u;
        if (bit(v, width() - 1)) flags |= sr_n;
        if (!(static_cast<u64>(v) & width_mask())) flags |= sr_z;
        if (overflow) flags |= sr_v | sr_l;
        const u32 cleared = sr_e | sr_u | sr_n | sr_z | sr_v | (carry >= 0 ? sr_c : 0);
        cpu.sr = (cpu.sr & ~cleared) | flags | (carry > 0 ? sr_c : 0);
    }

    // Arithmetic Saturation mode (3.2.3, SR.SM) limits an arithmetic result to 48 bits, 32 in SA
    // mode, by the three-bit test EXT[7], EXT[0], MSP[23], setting V; a rounding instruction
    // saturates to a rounded positive limit.
    void finish(u32 accumulator, i64 v, bool overflow, i32 carry, bool store, bool saturable, bool rounded = false) {
        if (saturable && (cpu.sr & sr_sm)) {
            const u32 w = width();
            const u32 test = (static_cast<u32>(bit(v, w - 1)) << 2) | (static_cast<u32>(bit(v, w - 8)) << 1) | static_cast<u32>(bit(v, w - 9));
            if (test != 0 && test != 7) {
                const i64 max = (static_cast<i64>(1) << (w - 9)) - 1;
                v = test < 4 ? (rounded ? max & ~static_cast<i64>(part_mask()) : max) : -(static_cast<i64>(1) << (w - 9));
                overflow = true;
            }
        }
        if (store) set_acc(accumulator, v);
        standard_flags(v, overflow, carry);
    }

    // Logical results: N the MSB of the part, Z over the part, V cleared.
    void logic_flags(u32 v) {
        const u32 top = part() - 1;
        cpu.sr = (cpu.sr & ~(sr_n | sr_z | sr_v)) | (((v >> top) & 1) ? sr_n : 0) | ((v & part_mask()) ? 0 : sr_z);
    }

    // Rounding at the LSP's MSB (moved by the scaling mode): two's complement (SR.RM) adds half an
    // LSB of the MSP; convergent rounding also clears the MSP's LSB when the LSP was exactly half.
    u32 rounding_position() const { return scaling() == 1 ? part() : scaling() == 2 ? part() - 2 : part() - 1; }
    i64 round(i64 v, bool &overflow) const {
        const u32 position = rounding_position();
        const sum r = add(v, static_cast<i64>(1) << position, 0);
        i64 x = r.value;
        const i64 low = (static_cast<i64>(1) << (position + 1)) - 1;
        if (!(cpu.sr & sr_rm) && !(x & low)) x &= ~(static_cast<i64>(1) << (position + 1));
        overflow = r.overflow;
        return x & ~low;
    }

    i64 offset_register(u32 rn) const { return compat() ? sext(cpu.n[rn] & 0xffff, 16) : sext(cpu.n[rn], 24); }
    // Rn plus an offset under Mn: linear ($xxFFFF), reverse carry ($xx0000), modulo M = m+1
    // ($xx0001-$xx7FFF) within the 2^k block holding Rn, where an offset that is a multiple of 2^k
    // moves to the same place in another block, or multiple wrap-around ($xx8001-$xxBFFF with
    // 2^k-1 below bit 14). Other values are reserved.
    bool modify(u32 rn, i64 offset, u32 &result) {
        const u32 m = cpu.m[rn] & 0xffff, mask = address_mask();
        const u32 r = cpu.r[rn] & mask;
        if (m == 0xffff) {
            result = static_cast<u32>(static_cast<i64>(r) + offset) & mask;
            return true;
        }
        if (m == 0) {
            const u32 magnitude = static_cast<u32>(offset < 0 ? -offset : offset) & 0xffffff;
            const u32 reversed = bitrev24(r), step = bitrev24(magnitude);
            result = bitrev24((offset < 0 ? reversed - step : reversed + step) & 0xffffff) & mask;
            return true;
        }
        if (m < 0x8000) {
            const u32 modulus = m + 1;
            u32 block = 1;
            while (block < modulus) block <<= 1;
            const i64 base = static_cast<i64>(r & ~(block - 1)), upper = base + m;
            const i64 magnitude = offset < 0 ? -offset : offset;
            i64 t = static_cast<i64>(r) + offset;
            if (magnitude && !(magnitude % block)) { }
            else if (offset > 0 && t > upper) t -= modulus;
            else if (offset < 0 && t < base) t += modulus;
            result = static_cast<u32>(t) & mask;
            return true;
        }
        if ((m & 0xc000) == 0x8000) {
            const u32 wrap = m & 0x3fff;
            if (wrap && !(wrap & (wrap + 1))) {
                result = ((r & ~wrap) | (static_cast<u32>(static_cast<i64>(r) + offset) & wrap)) & mask;
                return true;
            }
        }
        return fail(fault::mode);
    }
    struct address_update { bool active{}; u32 rn{}, value{}; };
    bool effective(const operand &target, u32 &address, address_update &update) {
        update = {};
        const u32 rn = target.rn & 7, r = cpu.r[rn] & address_mask();
        u32 value = 0;
        const auto post = [&](i64 offset) {
            if (!modify(rn, offset, value)) return false;
            address = r;
            update = {true, rn, value};
            return true;
        };
        switch (target.mode) {
            case 0: return post(-offset_register(rn));
            case 1: return post(offset_register(rn));
            case 2: return post(-1);
            case 3: return post(1);
            case 4: address = r; return true;
            case 5: return modify(rn, offset_register(rn), address);
            case 7: if (!modify(rn, -1, value)) return false; address = value; update = {true, rn, value}; return true;
            case operand::absolute: address = target.value & address_mask(); return true;
            case operand::displacement: return modify(rn, sext(target.value, 24), address);
            default: return fail(fault::mode);
        }
    }

    void apply(const address_update &u) { if (u.active) cpu.r[u.rn] = u.value & address_mask(); }

    bool extended() const { return cpu.omr & omr_sen; }
    void raise(u8 exception) { cpu.pending_exceptions |= exception; }
    // With the extension on (OMR.SEN) at most fourteen entries stay on chip: a push that fills the
    // chip moves the least recently used entry to EP (X memory, Y with OMR.XYS); a pull that
    // leaves one brings the most recently spilled entry back.
    bool spill() {
        const bool y = cpu.omr & omr_xys;
        while (extended() && cpu.sc > 14) {
            const u32 slot = (cpu.sp - cpu.sc + 1) & 15;
            if (!dsp.write_data(y, cpu.ep & 0xffffff, cpu.stack[slot].ssh) ||
               !dsp.write_data(y, (cpu.ep + 1) & 0xffffff, cpu.stack[slot].ssl))
                return fail(fault::data_address);
            cpu.ep = (cpu.ep + 2) & 0xffffff;
            cpu.sc = (cpu.sc - 1) & 0x1f;
            cpu.omr |= omr_wrp;
        }
        return true;
    }

    bool fill() {
        const bool y = cpu.omr & omr_xys;
        while (extended() && cpu.sc < 2 && cpu.sp > cpu.sc) {
            cpu.ep = (cpu.ep - 2) & 0xffffff;
            const u32 slot = (cpu.sp - cpu.sc) & 15;
            if (!dsp.read_data(y, cpu.ep, cpu.stack[slot].ssh) || !dsp.read_data(y, (cpu.ep + 1) & 0xffffff, cpu.stack[slot].ssl))
                return fail(fault::data_address);
            cpu.sc = (cpu.sc + 1) & 0x1f;
        }
        return true;
    }

    // Push: SP advances, then the entry is written. Without the extension a carry out of P[3:0]
    // sets SE, whose rising edge is the stack error exception; with it, SP = SZ sets EOV (the
    // exception on its rising edge too, per the OMR bit definitions).
    bool push_entry(u32 ssh, u32 ssl, bool keep_ssl = false) {
        if (!extended()) {
            const u32 p = cpu.sp & 15;
            u32 flags = cpu.sp & 0x30;
            if (p == 15) {
                if (!(flags & 0x10)) raise(exc_stack);
                flags |= 0x10;
            }
            cpu.sp = flags | ((p + 1) & 15);
        } else {
            if (cpu.sp == cpu.sz) {
                if (!(cpu.omr & omr_eov)) raise(exc_stack);
                cpu.omr |= omr_eov;
            }
            cpu.sp = (cpu.sp + 1) & 0xffffff;
        }
        auto &entry = cpu.stack[cpu.sp & 15];
        entry.ssh = ssh & 0xffffff;
        if (!keep_ssl) entry.ssl = ssl & 0xffffff;
        cpu.sc = (cpu.sc + 1) & 0x1f;
        return spill();
    }

    // Pull: the entry is read, then SP retreats. A borrow out of P[3:0] (SP = 0) sets SE and UF,
    // SP reading $3F; with the extension SP = 0 sets EUN.
    bool pull_entry(u32 &ssh, u32 &ssl) {
        const auto &entry = cpu.stack[cpu.sp & 15];
        ssh = entry.ssh;
        ssl = entry.ssl;
        if (!extended()) {
            const u32 p = cpu.sp & 15;
            if (!p) {
                if (!(cpu.sp & 0x10)) raise(exc_stack);
                cpu.sp = 0x3f;
            } else cpu.sp = (cpu.sp & 0x30) | (p - 1);
        } else {
            if (!cpu.sp) {
                if (!(cpu.omr & omr_eun)) raise(exc_stack);
                cpu.omr |= omr_eun;
            }
            cpu.sp = (cpu.sp - 1) & 0xffffff;
        }
        cpu.sc = (cpu.sc - 1) & 0x1f;
        return fill();
    }

    // A subroutine call stacks its return address and SR. Among a fast interrupt's words it forms
    // the long interrupt (2.3.2.5): the interrupted program's PC and SR are stacked, LF, the
    // scaling bits and SA clear, and the mask rises to these exceptions' level 3.
    //
    // A loop steps as its last word is fetched, so a call whose last word is at LA returns to where
    // the loop goes next: the top, or after the last pass the word after LA, with the loop's entries
    // off the stack before the return address goes on. Appendix A restricts the sequence and says it
    // "decrements LC twice"; a console counts LC down once, for a BSR of one or two words and for a
    // two-word JSR. The Thing's effects image ends a DOR #4 with such a BSR (P:769-76A).
    bool call(u32 return_pc, u32 target, u32 &next) {
        if (!vector_mode && (cpu.sr & sr_lf) && return_pc == ((cpu.la + 1) & 0xffffff)) {
            const u32 after = return_pc;
            if (!dsp.loop_step(return_pc, why)) return false;
            cpu.stepped_call = (cpu.sr & sr_lf) && after == ((cpu.la + 1) & 0xffffff);
        }
        if (!push_entry(vector_mode ? cpu.resume_pc : return_pc, cpu.sr)) return false;
        if (vector_mode) cpu.sr = (cpu.sr & ~(sr_lf | sr_s0 | sr_s1 | sr_sa)) | sr_i;
        next = target & 0xffffff;
        return true;
    }

    // End of a loop (count exhausted, ENDDO, BRKcc): LF and FV come back from the loop's stacked
    // SR, then LA and LC from the entry below it.
    bool end_loop() {
        u32 ssh, ssl;
        if (!pull_entry(ssh, ssl)) return false;
        cpu.sr = (cpu.sr & ~(sr_lf | sr_fv)) | (ssl & (sr_lf | sr_fv));
        if (!pull_entry(ssh, ssl)) return false;
        cpu.la = ssh;
        cpu.lc = ssl;
        return true;
    }

    // A full accumulator onto a bus: shifted by the scaling mode, limited when its integer portion
    // is in use (setting L), and S latched when the value grows into the bit below the MSP's MSB
    // (the S equations of table 5-1).
    void latch_scaling(i64 v) {
        const u32 w = width(), s = scaling();
        const u32 grow = s == 1 ? w - 9 : s == 2 ? w - 11 : w - 10;
        if (bit(v, grow) != bit(v, grow - 1)) cpu.sr |= sr_s;
    }

    u32 read_accumulator(u32 accumulator) {
        const i64 v = acc_value(accumulator);
        latch_scaling(v);
        if (extension_in_use(v)) {
            cpu.sr |= sr_l;
            return v < 0 ? (sixteen() ? 0xff8000 : 0x800000) : (sixteen() ? 0x007fff : 0x7fffff);
        }
        const u32 s = scaling(), shift = s == 1 ? part() + 1 : s == 2 ? part() - 1 : part();
        const u32 word = static_cast<u32>(static_cast<u64>(v >> shift)) & part_mask();
        return sixteen() ? static_cast<u32>(sext(word, 16)) & 0xffffff : word;
    }

    // A full accumulator onto both buses (48 bits, 32 in SA mode): the same scaling and limiting.
    void read_accumulator_long(u32 accumulator, u32 &high, u32 &low) {
        const i64 v = acc_value(accumulator);
        latch_scaling(v);
        if (extension_in_use(v)) {
            cpu.sr |= sr_l;
            if (sixteen()) {
                high = v < 0 ? 0xff8000 : 0x007fff;
                low = v < 0 ? 0 : 0xffff;
            } else {
                high = v < 0 ? 0x800000 : 0x7fffff;
                low = v < 0 ? 0 : 0xffffff;
            }
            return;
        }
        const u32 s = scaling();
        const i64 scaled = s == 1 ? v >> 1 : s == 2 ? v * 2 : v;
        if (sixteen()) {
            high = static_cast<u32>(sext((static_cast<u64>(scaled) >> 16) & 0xffff, 16)) & 0xffffff;
            low = static_cast<u32>(static_cast<u64>(scaled) & 0xffff);
        } else {
            high = static_cast<u32>((static_cast<u64>(scaled) >> 24) & 0xffffff);
            low = static_cast<u32>(static_cast<u64>(scaled) & 0xffffff);
        }
    }

    void write_accumulator_word(u32 accumulator, u32 value) { set_acc(accumulator, bus_word(value)); }
    // Partial data-ALU registers on the bus: a 16-bit datum in bits 23-8 travels right-aligned.
    u32 sixteen_out(u32 r) const { return sixteen() ? (r >> 8) & 0xffff : r; }
    u32 sixteen_in(u32 v) const { return sixteen() ? (v & 0xffff) << 8 : v & 0xffffff; }
    u32 compat_out(u32 v) const { return compat() ? v & 0xffff : v & 0xffffff; }
    bool read_register(u32 code, u32 &value) {
        switch (code) {
            case r_x0: case r_x1: case r_y0: case r_y1: value = sixteen_out(cpu.data[code - r_x0]); return true;
            case r_a0: case r_b0: value = sixteen_out(static_cast<u32>(cpu.accumulator[code & 1]) & 0xffffff); return true;
            case r_a1: case r_b1: value = sixteen_out(static_cast<u32>(cpu.accumulator[code & 1] >> 24) & 0xffffff); return true;
            case r_a2: case r_b2: value = static_cast<u32>(sext(cpu.accumulator[code & 1] >> 48, 8)) & 0xffffff; return true;
            case r_a: case r_b: value = read_accumulator(code & 1); return true;
            case r_ep: value = compat_out(cpu.ep); return true;
            case r_vba: value = compat_out(cpu.vba & 0xffff00); return true;
            case r_sc: value = cpu.sc & 0x1f; return true;
            case r_sz: value = compat_out(cpu.sz); return true;
            case r_sr: value = compat_out(cpu.sr); return true;
            case r_omr: value = compat_out(cpu.omr); return true;
            case r_sp: value = compat_out(cpu.sp); return true;
            case r_ssh: { u32 ssh, ssl; if (!pull_entry(ssh, ssl)) return false; value = compat_out(ssh); return true; }
            case r_ssl: value = compat_out(cpu.stack[cpu.sp & 15].ssl); return true;
            case r_la: value = compat_out(cpu.la); return true;
            case r_lc: value = compat_out(cpu.lc); return true;
            default:
                if (code >= r_r0 && code < r_r0 + 8) {
                    value = compat_out(cpu.r[code - r_r0]);
                    return true;
                }
                if (code >= r_n0 && code < r_n0 + 8) {
                    value = compat_out(cpu.n[code - r_n0]);
                    return true;
                }
                if (code >= r_m0 && code < r_m0 + 8) {
                    value = compat_out(cpu.m[code - r_m0]);
                    return true;
                }
                return fail(fault::mode);
        }
    }

    bool write_register(u32 code, u32 value) {
        value &= 0xffffff;
        const u32 narrow = compat_out(value);
        switch (code) {
            case r_x0: case r_x1: case r_y0: case r_y1: cpu.data[code - r_x0] = sixteen_in(value); return true;
            case r_a0: case r_b0: {
                u64 &a = cpu.accumulator[code & 1];
                a = (a & ~0xffffffull) | sixteen_in(value);
                return true;
            }
            case r_a1: case r_b1: {
                u64 &a = cpu.accumulator[code & 1];
                a = (a & ~(0xffffffull << 24)) | (static_cast<u64>(sixteen_in(value)) << 24);
                return true;
            }
            case r_a2: case r_b2: {
                u64 &a = cpu.accumulator[code & 1];
                a = (a & ~(0xffull << 48)) | (static_cast<u64>(value & 0xff) << 48);
                return true;
            }
            case r_a: case r_b: write_accumulator_word(code & 1, value); return true;
            case r_ep: cpu.ep = narrow; return true;
            case r_vba: cpu.vba = narrow & 0xffff00; return true;
            case r_sc: cpu.sc = value & 0x1f; return spill() && fill();
            case r_sz: cpu.sz = narrow; return true;
            // With SC set, SR and OMR writes leave their top byte.
            case r_sr: cpu.sr = (compat() ? (cpu.sr & 0xff0000) | (value & 0xffff) : value) & sr_writable; return true;
            case r_omr:
                cpu.omr = (compat() ? (cpu.omr & 0xff0000) | (value & 0xffff) : value) & omr_writable;
                // Without the extension SP is UF, SE and P alone, as its write keeps it.
                if (!extended()) cpu.sp &= 0x3f;
                return true;
            case r_sp: cpu.sp = extended() ? narrow : narrow & 0x3f; return true;
            case r_ssh: return push_entry(narrow, 0, true);
            case r_ssl: cpu.stack[cpu.sp & 15].ssl = narrow; return true;
            case r_la: cpu.la = narrow; return true;
            case r_lc: cpu.lc = narrow; return true;
            default:
                if (code >= r_r0 && code < r_r0 + 8) {
                    cpu.r[code - r_r0] = narrow;
                    return true;
                }
                if (code >= r_n0 && code < r_n0 + 8) {
                    cpu.n[code - r_n0] = narrow;
                    return true;
                }
                if (code >= r_m0 && code < r_m0 + 8) {
                    cpu.m[code - r_m0] = narrow;
                    return true;
                }
                return fail(fault::mode);
        }
    }

    // Immediate short data (#xx, 3.4.1.3): a signed fraction in the MSBs of X0-Y1, A and B; an
    // unsigned integer in the LSBs of A0-B1 (bits 15-8 in SA mode), A2/B2, and the AGU registers.
    bool write_short_immediate(u32 code, u32 imm) {
        imm &= 0xff;
        switch (code) {
            case r_x0: case r_x1: case r_y0: case r_y1: cpu.data[code - r_x0] = imm << 16; return true;
            case r_a: case r_b: cpu.accumulator[code & 1] = static_cast<u64>(sext(imm, 8) << 40) & mask56; return true;
            case r_a0: case r_b0: case r_a1: case r_b1: {
                const u32 shift = code >= r_a1 ? 24 : 0;
                u64 &a = cpu.accumulator[code & 1];
                a = (a & ~(0xffffffull << shift)) | (static_cast<u64>(sixteen() ? imm << 8 : imm) << shift);
                return true;
            }
            default: return write_register(code, imm);
        }
    }

    // The L: pairs (table 12-15): A10, B10, X, Y, A, B, AB, BA.
    bool read_long(u32 lll, u32 &high, u32 &low) {
        switch (lll & 7) {
            case 0: case 1:
                high = sixteen_out(static_cast<u32>(cpu.accumulator[lll & 1] >> 24) & 0xffffff);
                low = sixteen_out(static_cast<u32>(cpu.accumulator[lll & 1]) & 0xffffff);
                return true;
            case 2: high = sixteen_out(cpu.data[1]); low = sixteen_out(cpu.data[0]); return true;
            case 3: high = sixteen_out(cpu.data[3]); low = sixteen_out(cpu.data[2]); return true;
            case 4: case 5: read_accumulator_long(lll & 1, high, low); return true;
            case 6: high = read_accumulator(0); low = read_accumulator(1); return true;
            default: high = read_accumulator(1); low = read_accumulator(0); return true;
        }
    }

    bool write_long(u32 lll, u32 high, u32 low) {
        high &= 0xffffff;
        low &= 0xffffff;
        switch (lll & 7) {
            case 0: case 1: {
                u64 &a = cpu.accumulator[lll & 1];
                a = (a & (0xffull << 48)) | (static_cast<u64>(sixteen_in(high)) << 24) | sixteen_in(low);
                return true;
            }
            case 2: cpu.data[1] = sixteen_in(high); cpu.data[0] = sixteen_in(low); return true;
            case 3: cpu.data[3] = sixteen_in(high); cpu.data[2] = sixteen_in(low); return true;
            case 4: case 5:
                if (sixteen()) set_acc(lll & 1, sext((static_cast<u64>(high & 0xffff) << 16) | (low & 0xffff), 32));
                else set_acc(lll & 1, sext((static_cast<u64>(high) << 24) | low, 48));
                return true;
            case 6: write_accumulator_word(0, high); write_accumulator_word(1, low); return true;
            default: write_accumulator_word(1, high); write_accumulator_word(0, low); return true;
        }
    }

    u32 sss_register(u32 sss) const { // SSS/sss: A1, B1, X0, Y0, X1, Y1
        switch (sss) {
            case 2: return static_cast<u32>(cpu.accumulator[0] >> 24) & 0xffffff;
            case 3: return static_cast<u32>(cpu.accumulator[1] >> 24) & 0xffffff;
            case 4: return cpu.data[0];
            case 5: return cpu.data[2];
            case 6: return cpu.data[1];
            default: return cpu.data[3];
        }
    }

    u32 qqq_register(u32 qqq) const { // qqq: A0, B0, X0, Y0, X1, Y1
        switch (qqq) {
            case 2: return static_cast<u32>(cpu.accumulator[0]) & 0xffffff;
            case 3: return static_cast<u32>(cpu.accumulator[1]) & 0xffffff;
            default: return sss_register(qqq);
        }
    }

    // A six-bit shift count or control field of a 24-bit register, from its 16-bit datum in SA
    // mode (the fields EXTRACT and INSERT document at bits 13-8 and 21-16 there).
    u32 control_field(u32 r, u32 low) const { return ((sixteen() ? r >> 8 : r) >> low) & 63; }

    // Sixteen-bit compatibility (SR.SC): a 16-bit data address in $FF80-$FFFF is the on-chip peripheral space,
    // one-extended to $FFFF80-$FFFFFF. Program addresses stay zero-extended.
    u32 data_address(u32 address) const { return compat() ? sc_data_address(address) : address; }

    bool read_memory(u32 space, u32 address, u32 &value) {
        if (space == 2) return dsp.read_program(address, value) || fail(fault::program_address);
        return dsp.read_data(space == 1, data_address(address), value) || fail(fault::data_address);
    }

    bool write_memory(u32 space, u32 address, u32 value) {
        if (space == 2) return dsp.write_program(address, value & 0xffffff) || fail(fault::program_address);
        return dsp.write_data(space == 1, data_address(address), value & 0xffffff) || fail(fault::data_address);
    }

    bool read_operand(const operand &source, u32 space, u32 &value) {
        if (source.mode == operand::immediate) {
            value = source.value & 0xffffff;
            return true;
        }
        if (source.mode == operand::reg) return read_register(source.value, value);
        u32 address;
        address_update update;
        if (!effective(source, address, update) || !read_memory(space, address, value)) return false;
        apply(update);
        return true;
    }

    bool write_operand(const operand &destination, u32 space, u32 value) {
        if (destination.mode == operand::reg) return write_register(destination.value, value);
        if (destination.mode == operand::immediate) return fail(fault::mode);
        u32 address;
        address_update update;
        if (!effective(destination, address, update) || !write_memory(space, address, value)) return false;
        apply(update);
        return true;
    }

    // JJJ sources: 0 the other accumulator, 2 X, 3 Y, 4 X0, 5 Y0, 6 X1, 7 Y1.
    i64 jjj_source(u32 jjj, u32 accumulator) const {
        switch (jjj) {
            case 0: case 1: return acc_value(accumulator ^ 1);
            case 2: return long_word(cpu.data[1], cpu.data[0]);
            case 3: return long_word(cpu.data[3], cpu.data[2]);
            default: return register_word(cpu.data[jj_index[jjj - 4]]);
        }
    }

    // TFR/Tcc: a plain register transfer, without the shifter, limiter, flags or saturation.
    void transfer_source(u32 jjj, u32 accumulator) {
        if (jjj < 2) cpu.accumulator[accumulator & 1] = cpu.accumulator[(accumulator ^ 1) & 1];
        else set_acc(accumulator, jjj_source(jjj, accumulator));
    }

    // Arithmetic shifts of a whole accumulator (bit-field unit, no saturation): V when bit W-1
    // changes during the shift, C the last bit out (cleared for a zero count).
    void shift_left(u32 accumulator, i64 source, u32 count, bool c_affected = true) {
        const u32 w = width();
        i64 result = source;
        bool carry = false, overflow = false;
        if (count) {
            if (count < w) {
                result = sext(static_cast<u64>(source) << count, w);
                carry = bit(source, w - count);
                const i64 top = source >> (w - 1 - count);
                overflow = top != 0 && top != -1;
            } else {
                result = 0;
                carry = count == w && bit(source, 0);
                overflow = source != 0 && source != -1;
            }
        }
        set_acc(accumulator, result);
        standard_flags(result, overflow, c_affected ? static_cast<i32>(carry) : -1);
    }

    void shift_right(u32 accumulator, i64 source, u32 count, bool c_affected = true) {
        const u32 w = width();
        const i64 result = source >> std::min(count, 63u);
        const bool carry = count && (count <= w ? bit(source, count - 1) : source < 0);
        set_acc(accumulator, result);
        standard_flags(result, false, c_affected ? static_cast<i32>(carry) : -1);
    }

    // LSL/LSR on the MSP: zeros enter, C the last bit out.
    void logical_shift(u32 accumulator, bool left, u32 count) {
        const u32 p = part(), v = msp(accumulator);
        u32 result = 0;
        bool carry = false;
        if (left) {
            if (count && count <= p) carry = (v >> (p - count)) & 1;
            result = count < p ? (v << count) & part_mask() : 0;
        } else {
            if (count && count <= p) carry = (v >> (count - 1)) & 1;
            result = count < p ? v >> count : 0;
        }
        set_msp(accumulator, result);
        logic_flags(result);
        cpu.sr = (cpu.sr & ~sr_c) | (carry ? sr_c : 0);
    }

    // Fractional multiplication: the integer product shifted left once.
    i64 product(u32 s1, u32 s2, bool s1_unsigned, bool s2_unsigned) const {
        return multiplicand(s1, s1_unsigned) * multiplicand(s2, s2_unsigned) * 2;
    }

    // MPY/MAC/MPYR/MACR: C is unaffected.
    void multiply(u32 accumulator, i64 prod, u32 flags, bool saturable, u32 accumulate_shift = 0) {
        if (flags & 4) prod = -prod;
        i64 value = prod;
        bool overflow = false;
        if (flags & 2) {
            const sum r = add(acc_value(accumulator) >> accumulate_shift, prod, 0);
            value = r.value;
            overflow = r.overflow;
        }
        if (flags & 1) {
            bool rounded_overflow = false;
            value = round(value, rounded_overflow);
            overflow = overflow || rounded_overflow;
        }
        finish(accumulator, value, overflow, -1, true, saturable, flags & 1);
    }

    void run_alu(const alu_operation &alu) {
        const u32 accumulator = alu.accumulator;
        if (alu.kind == alu_operation::form::multiply) {
            const auto &pair = qqqq_pairs[alu.source & 7];
            const u32 s1 = cpu.data[pair[0]], s2 = cpu.data[pair[1]];
            // Double Precision Multiply mode (SR.DM, 3.2.4.1; not in SA mode) turns four
            // operations into the DSP56000 algorithm's steps: MPY Y0,X0 multiplies unsigned,
            // MAC X1,Y0 is DMACsu, MAC X0,Y1 is MACsu Y1,X0, and MAC Y1,X1 is DMACss.
            if ((cpu.sr & sr_dm) && !sixteen() && !(alu.flags & 5)) {
                const u32 q = alu.source & 7;
                const bool accumulate = alu.flags & 2;
                if (q == 5 && !accumulate) {
                    multiply(accumulator, product(s1, s2, true, true), alu.flags, false);
                    return;
                }
                if (q == 6 && accumulate) {
                    multiply(accumulator, product(s1, s2, false, true), alu.flags, false, 24);
                    return;
                }
                if (q == 4 && accumulate) {
                    multiply(accumulator, product(s2, s1, false, true), alu.flags, false);
                    return;
                }
                if (q == 7 && accumulate) {
                    multiply(accumulator, product(s1, s2, false, false), alu.flags, true, 24);
                    return;
                }
            }
            multiply(accumulator, product(s1, s2, false, false), alu.flags, true);
            return;
        }
        switch (alu.op) {
            case alu_op::add: case alu_op::adc: case alu_op::sub: case alu_op::sbc: case alu_op::cmp: {
                const bool with_carry = alu.op == alu_op::adc || alu.op == alu_op::sbc;
                const u32 carry_in = with_carry && (cpu.sr & sr_c) ? 1 : 0;
                const i64 s = jjj_source(alu.source, accumulator), dv = acc_value(accumulator);
                const sum r = (alu.op == alu_op::add || alu.op == alu_op::adc) ? add(dv, s, carry_in) : subtract(dv, s, carry_in);
                finish(accumulator, r.value, r.overflow, r.carry, alu.op != alu_op::cmp, true);
                return;
            }
            case alu_op::tfr: transfer_source(alu.source, accumulator); return;
            case alu_op::cmpm: {
                const u32 w = width();
                const auto magnitude = [&](i64 v) { return v < 0 ? sext(static_cast<u64>(-v), w) : v; };
                const sum r = subtract(magnitude(acc_value(accumulator)), magnitude(jjj_source(alu.source, accumulator)), 0);
                finish(accumulator, r.value, r.overflow, r.carry, false, true);
                return;
            }
            case alu_op::neg: {
                const sum r = subtract(0, acc_value(accumulator), 0);
                finish(accumulator, r.value, r.overflow, -1, true, true);
                return;
            }
            case alu_op::abs: {
                const i64 v = acc_value(accumulator);
                if (v >= 0) {
                    finish(accumulator, v, false, -1, true, true);
                    return;
                }
                const sum r = subtract(0, v, 0);
                finish(accumulator, r.value, r.overflow, -1, true, true);
                return;
            }
            case alu_op::clr: finish(accumulator, 0, false, -1, true, false); return;
            case alu_op::tst: standard_flags(acc_value(accumulator), false); return;
            case alu_op::rnd: {
                bool overflow = false;
                const i64 v = round(acc_value(accumulator), overflow);
                finish(accumulator, v, overflow, -1, true, true, true);
                return;
            }
            case alu_op::addr: case alu_op::subr: {
                const i64 half = acc_value(accumulator) >> 1, s = acc_value(accumulator ^ 1);
                const sum r = alu.op == alu_op::addr ? add(half, s, 0) : subtract(half, s, 0);
                finish(accumulator, r.value, r.overflow, r.carry, true, true);
                return;
            }
            case alu_op::addl: case alu_op::subl: {
                // 2D +- S: V also when the shift changes the MSB.
                const u32 w = width();
                const i64 dv = acc_value(accumulator);
                const i64 twice = sext(static_cast<u64>(dv) << 1, w);
                const bool shift_overflow = bit(dv, w - 1) != bit(dv, w - 2);
                const sum r = alu.op == alu_op::addl ? add(twice, acc_value(accumulator ^ 1), 0) : subtract(twice, acc_value(accumulator ^ 1), 0);
                finish(accumulator, r.value, r.overflow || shift_overflow, r.carry, true, true);
                return;
            }
            case alu_op::asl: shift_left(accumulator, acc_value(accumulator), 1); return;
            case alu_op::asr: shift_right(accumulator, acc_value(accumulator), 1); return;
            case alu_op::lsl: logical_shift(accumulator, true, 1); return;
            case alu_op::lsr: logical_shift(accumulator, false, 1); return;
            case alu_op::rol: case alu_op::ror: {
                const u32 p = part(), v = msp(accumulator), carry_in = (cpu.sr & sr_c) ? 1 : 0;
                const bool left = alu.op == alu_op::rol;
                const u32 carry = left ? (v >> (p - 1)) & 1 : v & 1;
                const u32 result = left ? ((v << 1) | carry_in) & part_mask() : (v >> 1) | (carry_in << (p - 1));
                set_msp(accumulator, result);
                logic_flags(result);
                cpu.sr = (cpu.sr & ~sr_c) | (carry ? sr_c : 0);
                return;
            }
            case alu_op::and_: case alu_op::or_: case alu_op::eor: {
                const u32 s = logic_source(cpu.data[jj_index[alu.source & 3]]), v = msp(accumulator);
                const u32 result = alu.op == alu_op::and_ ? v & s : alu.op == alu_op::or_ ? v | s : v ^ s;
                set_msp(accumulator, result);
                logic_flags(result);
                return;
            }
            case alu_op::not_: {
                const u32 result = ~msp(accumulator) & part_mask();
                set_msp(accumulator, result);
                logic_flags(result);
                return;
            }
            case alu_op::max: case alu_op::maxm: {
                // B := A when the full-width difference B - A (|B| - |A|) is negative or zero;
                // C set when no transfer happens.
                const u32 w = width();
                i64 a = acc_value(0), b = acc_value(1);
                if (alu.op == alu_op::maxm) {
                    a = a < 0 ? sext(static_cast<u64>(-a), w) : a;
                    b = b < 0 ? sext(static_cast<u64>(-b), w) : b;
                }
                const bool transfer = subtract(b, a, 0).value <= 0;
                if (transfer) cpu.accumulator[1] = cpu.accumulator[0];
                cpu.sr = (cpu.sr & ~sr_c) | (transfer ? 0 : sr_c);
                return;
            }
        }
    }
};
}

bool core::execute(const instruction &ins, u32 pc, u32 &next, fault &why) {
    engine executor{*this, cpu};
    const auto finish = [&](bool ok) {
        if (ok && executor.why == fault::none) return true;
        why = executor.why != fault::none ? executor.why : fault::mode;
        return false;
    };
    switch (ins.kind) {
    case op::nop: return true;
    case op::cache:
        // The cache instructions trap as illegal with the cache disabled.
        if (!(cpu.sr & sr_ce)) {
            cpu.illegal_pc = pc;
            executor.raise(exc_illegal);
            return true;
        }
        if (ins.a) {
            u32 address;
            engine::address_update update;
            if (!executor.effective(ins.at, address, update)) return finish(false);
            executor.apply(update);
        }
        return true;
    case op::illegal: cpu.illegal_pc = pc; executor.raise(exc_illegal); return true;
    case op::trap: if (executor.condition_holds(ins.condition)) executor.raise(exc_trap); return true;
    case op::debug:
        // DEBUG waits for OnCE commands.
        if (executor.condition_holds(ins.condition)) cpu.halted = true;
        return true;
    case op::halt: cpu.halted = true; return true;
    case op::dsp_reset:
        // RESET: the on-chip peripherals return to their reset state; the core is untouched.
        dma = dma_state{};
        return true;
    case op::rts: {
        u32 ssh, ssl;
        if (!executor.pull_entry(ssh, ssl)) return finish(false);
        next = ssh & 0xffffff;
        return finish(true);
    }
    case op::rti: {
        u32 ssh, ssl;
        if (!executor.pull_entry(ssh, ssl)) return finish(false);
        next = ssh & 0xffffff;
        cpu.sr = ssl & sr_writable;
        return finish(true);
    }
    case op::enddo: return finish(executor.end_loop());
    case op::brk: {
        if (!executor.condition_holds(ins.condition)) return true;
        const u32 last = cpu.la;
        if (!executor.end_loop()) return finish(false);
        next = (last + 1) & 0xffffff;
        return finish(true);
    }
    case op::jump: {
        u32 target = ins.target;
        if (ins.a) {
            // The address register update happens whether or not the jump is taken.
            engine::address_update update;
            if (!executor.effective(ins.at, target, update)) return finish(false);
            executor.apply(update);
        }
        if (!executor.condition_holds(ins.condition)) return finish(true);
        if (ins.flags & 1) return finish(executor.call(next, target, next));
        next = target & 0xffffff;
        return finish(true);
    }
    case op::branch: {
        if (!executor.condition_holds(ins.condition)) return true;
        const u32 target = (pc + (ins.a ? cpu.r[ins.b & 7] : ins.target)) & 0xffffff;
        if (ins.flags & 1) return finish(executor.call(next, target, next));
        next = target;
        return true;
    }
    case op::bit_branch: {
        u32 value;
        if (!executor.read_operand(ins.at, ins.c, value)) return finish(false);
        if (static_cast<bool>((value >> ins.b) & 1) != static_cast<bool>(ins.flags & 1)) return finish(true);
        const u32 target = ((ins.flags & 4) ? pc + ins.target : ins.target) & 0xffffff;
        if (ins.flags & 2) return finish(executor.call(next, target, next));
        next = target;
        return finish(true);
    }
    case op::bit_op: {
        // Read-modify-write of one bit. C receives the tested bit, except that clearing, setting
        // or changing a bit of SR itself only changes that bit.
        const bool in_memory = ins.at.mode != operand::reg;
        const bool sr = !in_memory && ins.at.value == r_sr;
        u32 value, address = 0;
        engine::address_update update;
        if (in_memory) {
            if (!executor.effective(ins.at, address, update) || !executor.read_memory(ins.c, address, value)) return finish(false);
        } else if (!executor.read_register(ins.at.value, value)) return finish(false);
        const u32 mask = 1u << ins.b;
        const bool tested = value & mask;
        if (ins.a != 3) {
            const u32 changed = ins.a == 0 ? value & ~mask : ins.a == 1 ? value | mask : value ^ mask;
            if (in_memory) { if (!executor.write_memory(ins.c, address, changed)) return finish(false); }
            else if (!executor.write_register(ins.at.value, changed)) return finish(false);
        }
        if (!(sr && ins.a != 3)) cpu.sr = (cpu.sr & ~sr_c) | (tested ? sr_c : 0);
        executor.apply(update);
        return finish(true);
    }
    case op::do_loop: {
        // LA and LC are stacked first, so DO SP loads the new SP and DO SSL the old LC. The count
        // loads LC, PC and SR are stacked, LA takes the last address and LF sets. DO FOREVER sets
        // FV and leaves LC; a counted DO clears FV, or a loop nested in a DO FOREVER would inherit
        // it. A zero count skips the body unless SC is set, where it means 65536.
        const u32 loop_end = ((ins.flags & 1) ? pc + ins.target : ins.target) & 0xffffff;
        if (!executor.push_entry(cpu.la, cpu.lc)) return finish(false);
        if (!ins.a) {
            u32 count;
            if (!executor.read_operand(ins.at, ins.c, count)) return finish(false);
            cpu.lc = count & executor.address_mask();
        }
        if (!executor.push_entry(next, cpu.sr)) return finish(false);
        cpu.la = loop_end;
        cpu.sr = (cpu.sr & ~sr_fv) | sr_lf | (ins.a ? sr_fv : 0);
        if (!ins.a && !cpu.lc && !executor.compat()) {
            if (!executor.end_loop()) return finish(false);
            next = (loop_end + 1) & 0xffffff;
        }
        return finish(true);
    }
    case op::rep: {
        // LC is saved, loaded with the count, and the next word is latched to run count times before LC
        // comes back. A zero count is annulled (A.2.6.6; a console runs the word no times, not the 65,536
        // of REP's own page): the word is passed over and LC kept, and a word at LA steps the loop. In SC
        // mode it means 65536, as DO's does.
        u32 count;
        if (!executor.read_operand(ins.at, ins.c, count)) return finish(false);
        count &= executor.address_mask();
        u32 word;
        if (!read_program(next, word)) {
            why = fault::program_address;
            return false;
        }
        cpu.saved_lc = cpu.lc;
        cpu.repeat_pc = next;
        cpu.repeat_opcode = word & 0xffffff;
        if (!count && !(cpu.sr & sr_sc)) {
            next = (next + 1) & 0xffffff;
            return loop_step(next, why) && finish(true);
        }
        cpu.lc = count;
        cpu.repeat_left = count ? count : 65536;
        return finish(true);
    }
    case op::parallel: {
        // Every move source is read and every address formed before the data-ALU operation;
        // registers and memory are written after it.
        u32 values[2][2]{}, addresses[2]{};
        engine::address_update updates[2]{};
        for (u32 n = 0; n < 2; ++n) {
            const transfer &t = ins.moves[n];
            switch (t.kind) {
                case transfer::form::none: case transfer::form::immediate: case transfer::form::short_immediate: break;
                case transfer::form::update: {
                    u32 unused;
                    if (!executor.effective(t.at, unused, updates[n])) return finish(false);
                    break;
                }
                case transfer::form::reg:
                    if (!executor.read_register(t.source, values[n][0])) return finish(false);
                    break;
                case transfer::form::memory:
                    if (!executor.effective(t.at, addresses[n], updates[n])) return finish(false);
                    if (t.load) { if (!executor.read_memory(t.y, addresses[n], values[n][0])) return finish(false); }
                    else if (!executor.read_register(t.reg, values[n][0])) return finish(false);
                    break;
                case transfer::form::long_memory:
                    if (!executor.effective(t.at, addresses[n], updates[n])) return finish(false);
                    if (t.load) {
                        if (!executor.read_memory(0, addresses[n], values[n][0]) || !executor.read_memory(1, addresses[n], values[n][1]))
                            return finish(false);
                    } else if (!executor.read_long(t.reg, values[n][0], values[n][1])) return finish(false);
                    break;
            }
        }
        if (ins.alu.kind != alu_operation::form::none && executor.condition_holds(ins.condition)) {
            const u32 ccr = cpu.sr & 0xff;
            executor.run_alu(ins.alu);
            if (ins.condition_keeps_ccr) cpu.sr = (cpu.sr & ~0xffu) | ccr;
        }
        for (u32 n = 0; n < 2; ++n) {
            const transfer &t = ins.moves[n];
            bool ok = true;
            switch (t.kind) {
                case transfer::form::none: case transfer::form::update: break;
                case transfer::form::reg: ok = executor.write_register(t.reg, values[n][0]); break;
                case transfer::form::immediate: ok = executor.write_register(t.reg, t.at.value); break;
                case transfer::form::short_immediate: ok = executor.write_short_immediate(t.reg, t.at.value); break;
                case transfer::form::memory:
                    ok = t.load ? executor.write_register(t.reg, values[n][0]) : executor.write_memory(t.y, addresses[n], values[n][0]);
                    break;
                case transfer::form::long_memory:
                    ok = t.load ? executor.write_long(t.reg, values[n][0], values[n][1]) :
                        (executor.write_memory(0, addresses[n], values[n][0]) && executor.write_memory(1, addresses[n], values[n][1]));
                    break;
            }
            if (!ok) return finish(false);
        }
        // The address registers update last; a move into the same register takes precedence.
        for (const auto &update : updates) {
            bool moved = false;
            for (const transfer &t : ins.moves) {
                const bool writes = t.kind == transfer::form::reg || t.kind == transfer::form::immediate ||
                                  t.kind == transfer::form::short_immediate || (t.kind == transfer::form::memory && t.load);
                moved = moved || (writes && t.reg == r_r0 + update.rn);
            }
            if (!moved) executor.apply(update);
        }
        return finish(true);
    }
    case op::move_disp: {
        u32 address, value;
        engine::address_update unused;
        if (!executor.effective(ins.at, address, unused)) return finish(false);
        if (ins.flags & 1) return finish(executor.read_memory(ins.c, address, value) && executor.write_register(ins.a, value));
        return finish(executor.read_register(ins.a, value) && executor.write_memory(ins.c, address, value));
    }
    case op::movec: {
        u32 value;
        const u32 control = 32 + ins.a;
        if (ins.flags & 1) return finish(executor.read_operand(ins.at, ins.c, value) && executor.write_register(control, value));
        return finish(executor.read_register(control, value) && executor.write_operand(ins.at, ins.c, value));
    }
    case op::movem: {
        u32 value;
        if (ins.flags & 1) return finish(executor.read_operand(ins.at, 2, value) && executor.write_register(ins.a, value));
        return finish(executor.read_register(ins.a, value) && executor.write_operand(ins.at, 2, value));
    }
    case op::movep: {
        u32 value;
        if (ins.flags & 1) return finish(executor.read_operand(ins.second, ins.b, value) && executor.write_operand(ins.at, ins.c, value));
        return finish(executor.read_operand(ins.at, ins.c, value) && executor.write_operand(ins.second, ins.b, value));
    }
    case op::lua: {
        // The address the mode would leave in Rn (or Rn plus a displacement); Rn is unchanged.
        u32 value;
        if (ins.at.mode == operand::displacement) {
            if (!executor.modify(ins.at.rn & 7, sext(ins.at.value, 24), value)) return finish(false);
        } else {
            u32 address;
            engine::address_update update;
            if (!executor.effective(ins.at, address, update)) return finish(false);
            value = update.active ? update.value : address;
        }
        return finish(executor.write_register(ins.a, value));
    }
    case op::lra:
        return finish(executor.write_register(ins.c, (pc + (ins.a ? cpu.r[ins.b & 7] : ins.target)) & 0xffffff));
    case op::vsl: {
        // X:ea = S[47:24]; Y:ea = S[22:0] shifted left with bit i entering the LSB.
        u32 address;
        engine::address_update update;
        if (!executor.effective(ins.at, address, update)) return finish(false);
        const u64 a = cpu.accumulator[ins.a & 1];
        if (!executor.write_memory(0, address, static_cast<u32>(a >> 24) & 0xffffff) ||
           !executor.write_memory(1, address, ((static_cast<u32>(a) << 1) | ins.b) & 0xffffff)) return finish(false);
        executor.apply(update);
        return finish(true);
    }
    case op::alu_imm: {
        // A six-bit immediate is an unsigned integer right-aligned in a 24-bit word; either width
        // then enters the data ALU as a word.
        const u32 accumulator = ins.b, imm = (ins.flags & 1) ? ins.imm & 0xffffff : ins.imm & 63;
        if (ins.a == 0 || ins.a == 4 || ins.a == 5) {
            const i64 s = executor.bus_word(imm), dv = executor.acc_value(accumulator);
            const engine::sum r = ins.a == 0 ? executor.add(dv, s, 0) : executor.subtract(dv, s, 0);
            executor.finish(accumulator, r.value, r.overflow, r.carry, ins.a != 5, true);
            return true;
        }
        const u32 s = executor.sixteen() ? imm & 0xffff : imm, v = executor.msp(accumulator);
        const u32 result = ins.a == 6 ? v & s : ins.a == 2 ? v | s : v ^ s;
        executor.set_msp(accumulator, result);
        executor.logic_flags(result);
        return true;
    }
    case op::logic_control: {
        // MR and CCR are SR's middle and low bytes; COM and EOM are OMR's low and middle bytes.
        u32 &reg = ins.a < 2 ? cpu.sr : cpu.omr;
        const u32 shift = (ins.a == 0 || ins.a == 3) ? 8 : 0, byte = (reg >> shift) & 0xff;
        const u32 result = (ins.flags & 1) ? (byte | ins.imm) : (byte & ins.imm);
        reg = (reg & ~(0xffu << shift)) | ((result & 0xff) << shift);
        reg &= ins.a < 2 ? sr_writable : omr_writable;
        if (ins.a >= 2 && !(cpu.omr & omr_sen)) cpu.sp &= 0x3f; // without the extension, SP is UF, SE and P alone
        return true;
    }
    case op::shift: {
        const u32 count = (ins.flags & 2) ? executor.control_field(executor.sss_register(ins.imm), 0) : ins.imm;
        switch (ins.a) {
            case 0: executor.shift_left(ins.b, executor.acc_value(ins.c), count); break;
            case 1: executor.shift_right(ins.b, executor.acc_value(ins.c), count); break;
            default: executor.logical_shift(ins.b, ins.a == 2, count); break;
        }
        return true;
    }
    case op::inc_dec: {
        const i64 dv = executor.acc_value(ins.b);
        const engine::sum r = ins.a ? executor.subtract(dv, 1, 0) : executor.add(dv, 1, 0);
        executor.finish(ins.b, r.value, r.overflow, r.carry, true, true);
        return true;
    }
    case op::div: {
        // One nonrestoring division step: D shifts left taking C into its LSB, then the divisor
        // is added when the signs of D and S differ and subtracted when they match. C = NOT the
        // result's sign (the quotient bit); V (and L) when the shift changed the sign.
        const u32 w = executor.width();
        const i64 dv = executor.acc_value(ins.b), s = executor.register_word(cpu.data[jj_index[ins.a & 3]]);
        const bool differ = (dv < 0) != (s < 0), overflow = engine::bit(dv, w - 1) != engine::bit(dv, w - 2);
        const i64 shifted = sext((static_cast<u64>(dv) << 1) | ((cpu.sr & sr_c) ? 1 : 0), w);
        const engine::sum r = differ ? executor.add(shifted, s, 0) : executor.subtract(shifted, s, 0);
        executor.set_acc(ins.b, r.value);
        cpu.sr = (cpu.sr & ~(sr_c | sr_v)) | (engine::bit(r.value, w - 1) ? 0 : sr_c) | (overflow ? sr_v | sr_l : 0);
        return true;
    }
    case op::norm: {
        // One normalization step from the current E, U and Z: ASL and Rn-1 when the extension is
        // unused, the value unnormalized and not zero; ASR and Rn+1 when the extension is in use;
        // otherwise nothing.
        const bool E = cpu.sr & sr_e, U = cpu.sr & sr_u, Z = cpu.sr & sr_z;
        if (!E && U && !Z) {
            u32 value;
            if (!executor.modify(ins.a & 7, -1, value)) return finish(false);
            executor.shift_left(ins.b, executor.acc_value(ins.b), 1, false);
            cpu.r[ins.a & 7] = value;
        } else if (E) {
            u32 value;
            if (!executor.modify(ins.a & 7, 1, value)) return finish(false);
            executor.shift_right(ins.b, executor.acc_value(ins.b), 1, false);
            cpu.r[ins.a & 7] = value;
        }
        return finish(true);
    }
    case op::normf: {
        // Shift by the signed count in S (the 16-bit datum in SA mode): right when positive, left
        // when negative. C is unaffected.
        const u32 raw = executor.sss_register(ins.a);
        const i64 count = executor.sixteen() ? sext((raw >> 8) & 0xffff, 16) : sext(raw, 24);
        const i64 dv = executor.acc_value(ins.b);
        if (count >= 0) executor.shift_right(ins.b, dv, static_cast<u32>(std::min<i64>(count, 63)), false);
        else executor.shift_left(ins.b, dv, static_cast<u32>(std::min<i64>(-count, 63)), false);
        return true;
    }
    case op::clb: {
        // Nine minus the run of leading bits equal to the MSB, as a signed integer in D's MSP (the
        // LSP cleared, the extension sign-extended); zero for a zero source.
        const u32 w = executor.width();
        const i64 sv = executor.acc_value(ins.a);
        i64 result = 0;
        if (sv) {
            const bool sign = engine::bit(sv, w - 1);
            u32 run = 0;
            while (run < w && engine::bit(sv, w - 1 - run) == sign) ++run;
            result = 9 - static_cast<i64>(run);
        }
        executor.set_acc(ins.b, result * (static_cast<i64>(1) << executor.part()));
        executor.logic_flags(static_cast<u32>(result) & executor.part_mask());
        return true;
    }
    case op::merge: {
        // {S[11:0], D[35:24]} into D[47:24]; in SA mode {S[15:8], D[39:32]} into D[47:32].
        const u32 s = executor.sss_register(ins.a), v = executor.msp(ins.b);
        const u32 result = executor.sixteen() ? (((s >> 8) & 0xff) << 8) | (v & 0xff) : ((s & 0xfff) << 12) | (v & 0xfff);
        executor.set_msp(ins.b, result);
        executor.logic_flags(result);
        return true;
    }
    case op::extract: case op::insert: {
        // The control word holds the width in bits 17-12 and the offset in bits 5-0 (bits 21-16
        // and 13-8 in SA mode). EXTRACT(U) right-aligns the field of S2 in D, sign- or
        // zero-extended; INSERT places S2's low bits at the offset, leaving D's other bits. In SA
        // mode the INSERT offset carries a bias of 16 (3.4.2).
        const u32 control = (ins.flags & 2) ? ins.imm : executor.sss_register(ins.a);
        const u32 w = executor.width(), field_width = executor.control_field(control, 12), offset = executor.control_field(control, 0);
        const u64 field_mask = (1ull << field_width) - 1;
        i64 result;
        if (ins.kind == op::extract) {
            const u64 source = static_cast<u64>(executor.acc_value(ins.c)) & executor.width_mask();
            u64 field = (source >> offset) & field_mask;
            if (!(ins.flags & 1) && field_width) field = static_cast<u64>(sext(field, field_width));
            result = sext(field, w);
        } else {
            const u64 source = executor.logic_source(executor.qqq_register(ins.c)) & field_mask;
            const i32 place = static_cast<i32>(offset) - (executor.sixteen() ? 16 : 0);
            const u64 placed = place >= 0 ? source << place : source >> -place;
            const u64 placed_mask = (place >= 0 ? field_mask << place : field_mask >> -place) & executor.width_mask();
            const u64 dv = static_cast<u64>(executor.acc_value(ins.b)) & executor.width_mask();
            result = sext((dv & ~placed_mask) | (placed & placed_mask), w);
        }
        executor.set_acc(ins.b, result);
        executor.standard_flags(result, false, 0);
        return true;
    }
    case op::cmpu: {
        // S2 - S1 as unsigned 48-bit values (32 in SA mode), the extension ignored; a word S1 is
        // left-aligned and zero-filled. V is cleared.
        const u32 bits = executor.width() - 8;
        const u64 mask = (1ull << bits) - 1;
        const u64 s2 = static_cast<u64>(executor.acc_value(ins.b)) & mask;
        const u64 s1 = ins.a ? static_cast<u64>(executor.register_word(cpu.data[jj_index[(ins.a - 4) & 3]])) & mask : static_cast<u64>(executor.acc_value(ins.b ^ 1)) & mask;
        const u64 result = (s2 - s1) & mask;
        cpu.sr = (cpu.sr & ~(sr_c | sr_v | sr_z | sr_n)) | (s1 > s2 ? sr_c : 0) | (result ? 0 : sr_z) | (((result >> (bits - 1)) & 1) ? sr_n : 0);
        return true;
    }
    case op::multiply_n: {
        // S times 2^-n.
        const i64 s = executor.multiplicand(cpu.data[qq_n_index[ins.a & 3]], false);
        const u32 n = ins.imm & 31, p = executor.part();
        executor.multiply(ins.b, n <= p ? s * (static_cast<i64>(1) << (p - n)) : s >> (n - p), ins.flags, true);
        return true;
    }
    case op::multiply_imm: {
        const i64 imm = executor.sixteen() ? sext(ins.imm & 0xffff, 16) : sext(ins.imm, 24);
        executor.multiply(ins.b, imm * executor.multiplicand(cpu.data[jj_index[ins.a & 3]], false) * 2, ins.flags, true);
        return true;
    }
    case op::multiply_su: {
        // Signed times unsigned, or unsigned times unsigned; never saturated.
        const auto &pair = qqqq_pairs[ins.a & 15];
        const i64 prod = executor.product(cpu.data[pair[0]], cpu.data[pair[1]], ins.flags & 4, true);
        executor.multiply(ins.b, prod, ((ins.flags & 1) ? 4u : 0u) | ((ins.flags & 2) ? 2u : 0u), false);
        return true;
    }
    case op::dmac: {
        // The accumulator shifts right by a part (24 bits, 16 in SA mode) before the product is
        // added; only the signed form saturates.
        const auto &pair = qqqq_pairs[ins.a & 15];
        const u32 mode = (ins.flags >> 1) & 3; // 0 ss, 2 su, 3 uu
        const i64 prod = executor.product(cpu.data[pair[0]], cpu.data[pair[1]], mode == 3, mode >= 2);
        executor.multiply(ins.b, prod, ((ins.flags & 1) ? 4u : 0u) | 2u, mode == 0, executor.part());
        return true;
    }
    case op::tcc:
        if (!executor.condition_holds(ins.condition)) return true;
        if (ins.flags & 1) executor.transfer_source(ins.a, ins.b);
        if (ins.flags & 2) cpu.r[ins.imm & 7] = cpu.r[ins.c & 7];
        return true;
    }
    why = fault::mode;
    return false;
}

bool core::decode_cached(u32 pc, u32 op, bool repeated, instruction &ins, fault &why) {
    decode_cache_entry *entry = nullptr;
    if (repeated) entry = &repeat_decode_cache;
    else if (pc < decode_cache_words) {
        if (decode_cache.empty()) decode_cache.resize(decode_cache_words);
        entry = &decode_cache[pc];
    }
    if (entry && entry->valid) {
        bool matches = entry->opcode == op;
        if (repeated) matches = matches && repeat_decode_pc == pc;
        if (matches && entry->decoded.words == 2) {
            u32 extension;
            matches = read_program((pc + 1) & 0xffffff, extension) && extension == entry->extension;
        }
        if (matches) {
            ins = entry->decoded;
            ++decode_cache_stats.hits;
            return true;
        }
        ++decode_cache_stats.replacements;
    }
    ++decode_cache_stats.misses;
    if (!decode(pc, op, repeated, ins, why)) return false;
    if (entry) {
        entry->decoded = ins;
        entry->opcode = op;
        entry->extension = 0;
        entry->valid = true;
        if (repeated) repeat_decode_pc = pc;
        if (ins.words == 2) read_program((pc + 1) & 0xffffff, entry->extension);
    }
    return true;
}

bool core::run(u64 limit, u64 &executed) {
    if (jit && jit->check) return jit->census ? run_loop<true, true>(limit, executed) : run_loop<true, false>(limit, executed);
    if (jit && jit->census) return run_loop<false, true>(limit, executed);
    return run_loop<false, false>(limit, executed);
}

template<bool check, bool census>
bool core::run_loop(u64 limit, u64 &executed) {
    executed = 0;
    ++run_calls;
    const u64 starts = dma.starts;
    while (executed < limit) {
        if (cpu.halted) {
            const u64 idle = limit - executed;
            cpu.instructions += idle;
            executed += idle;
            retire_dma();
            break;
        }
        if (jit) {
            if (cpu.stopped != fault::none) return false;
            u64 ran = 0;
            u32 reason = 0;
            bool entered = jit_run<check, census>(limit - executed, ran, reason);
            if (!entered) {
                const bool compiling = jit_compile_now(cpu.pc);
                entered = jit_run<check, census>(limit - executed, ran, reason);
                if (!entered && compiling) {
                    for (u32 k = 0; k < 32 && executed < limit; ++k) {
                        if (!execute_one()) return false;
                        ++executed;
                        ++ran_instructions;
                        if (dma.starts != starts || cpu.frame_wait || cpu.halted) break;
                    }
                    if (dma.starts != starts || cpu.frame_wait) break;
                    continue;
                }
            }
            if (!entered) {
                const u32 pc = cpu.vector_left ? cpu.vector_pc : cpu.pc;
                u32 word;
                if ((!cpu.vector_left && cpu.repeat_left) || read_program(pc, word)) {
                    std::fprintf(stderr, "[dsp-jit] no region compiles at %04x (sr %06x)\n", pc, cpu.sr);
                    std::abort();
                }
                cpu.stopped = fault::program_address;
                cpu.fault_word = pc;
                return false;
            }
            executed += ran;
            ran_instructions += ran;
            if (reason == static_cast<u32>(JIT::exit::stopped)) return false;
            if (reason == static_cast<u32>(JIT::exit::interpret)) {
                jit_mark_checked(cpu.pc);
                if (!execute_one()) return false;
                ++executed;
                ++ran_instructions;
                if (dma.starts != starts || cpu.frame_wait) break;
                continue;
            }
            if (!ran) {
                std::fprintf(stderr, "[dsp-jit] a region at %04x returned without running\n", cpu.pc);
                std::abort();
            }
            if (dma.starts != starts || cpu.frame_wait) break;
            continue;
        }
        if (!execute_one()) return false;
        ++executed;
        ++ran_instructions;
        if (dma.starts != starts || cpu.frame_wait) break;
    }
    return true;
}

bool core::execute_one() {
    if (cpu.stopped != fault::none) return false;
    if (cpu.halted) {
        ++cpu.instructions;
        retire_dma();
        return true;
    }
    const auto stop = [&](fault reason, u32 word) {
        cpu.stopped = reason;
        cpu.fault_word = word;
        return false;
    };
    // A fast interrupt's vector words run in place of the next fetches with PC frozen; a REP's
    // latched instruction runs from its register without refetching.
    const bool in_vector = cpu.vector_left != 0;
    const bool repeated = !in_vector && cpu.repeat_left != 0;
    const u32 pc = in_vector ? cpu.vector_pc : repeated ? cpu.repeat_pc : cpu.pc;
    u32 word;
    if (repeated) word = cpu.repeat_opcode;
    else if (!read_program(pc, word)) return stop(fault::program_address, pc);
    instruction ins;
    fault why = fault::none;
    if (!decode_cached(pc, word, repeated, ins, why)) {
        if (why != fault::opcode) return stop(why, word);
        // An undefined operation code executes as ILLEGAL (2.3.2.2).
        ins = instruction{};
        ins.kind = op::illegal;
    }
    if (in_vector) {
        // Instructions a fast interrupt routine may not contain (A.3.7).
        switch (ins.kind) {
            case op::do_loop: case op::rep: case op::enddo: case op::brk: case op::rts: case op::rti:
            case op::halt: case op::trap:
                return stop(fault::mode, word);
            default: break;
        }
    }
    const u32 fall_through = (pc + ins.words) & 0xffffff;
    u32 next = fall_through;
    if (!execute(ins, pc, next, why)) return stop(why, word);
    if (repeated) {
        if (cpu.repeat_left > 1) {
            --cpu.repeat_left;
            cpu.lc = (cpu.lc - 1) & (cpu.sr & sr_sc ? 0xffff : 0xffffff);
            next = cpu.repeat_pc;
        } else {
            cpu.repeat_left = 0;
            cpu.lc = cpu.saved_lc;
        }
    }
    if (in_vector) {
        // A change of flow ends the fast interrupt: a JSR-type call has formed the long interrupt,
        // a plain jump continues where it went.
        if (next != fall_through) {
            cpu.vector_left = 0;
            cpu.pc = next;
        } else {
            cpu.vector_pc = next;
            cpu.vector_left = ins.words >= cpu.vector_left ? 0 : cpu.vector_left - ins.words;
        }
    } else {
        // The loop steps when the instruction whose last word is at LA completes (a REP's latched
        // instruction after its final pass). Falling through goes to the loop's top. A taken jump,
        // branch, bit branch or RTS still counts LC down, or ends the loop at LC 1, and goes on to its
        // target: measured on a console for Jcc, JMP of one and two words, JCLR, Bcc and RTS. A call has
        // stepped already (call). A taken jump to the word after LA reads as falling through.
        if ((cpu.sr & sr_lf) && fall_through == ((cpu.la + 1) & 0xffffff) && !cpu.repeat_left &&
            !std::exchange(cpu.stepped_call, false)) {
            if (next == fall_through) {
                if (!loop_step(next, why)) return stop(why, word);
            } else if (ins.kind == op::jump || ins.kind == op::branch || ins.kind == op::bit_branch || ins.kind == op::rts) {
                u32 past = fall_through;
                if (!loop_step(past, why)) return stop(why, word);
            }
        }
        cpu.pc = next;
    }
    // Exceptions the instruction raised are taken once it completes, except inside a REP or a
    // fast interrupt (neither is interruptible).
    if (cpu.pending_exceptions && !cpu.repeat_left && !cpu.vector_left && !cpu.halted) take_exception();
    ++cpu.instructions;
    retire_dma();
    return true;
}

// The highest-priority pending exception runs its two vector words; the rest stay pending.
void core::take_exception() {
    u32 index = 0;
    while (!(cpu.pending_exceptions & (1u << index))) ++index;
    cpu.pending_exceptions &= static_cast<u8>(~(1u << index));
    ++cpu.exceptions_taken[index];
    if (index == 1) report_illegal();
    cpu.resume_pc = cpu.pc;
    cpu.vector_pc = ((cpu.vba & 0xffff00) + 2 + 2 * index) & 0xffffff;
    cpu.vector_left = 2;
}

// An illegal instruction (2.3.2.2): an undefined operation code, ILLEGAL (13-76), or a cache
// instruction with the cache disabled (8.3-8.5).
void core::report_illegal() const {
    static std::mutex lock;
    static std::set<std::tuple<bool, u32, u32>> said;
    const u32 pc = cpu.illegal_pc;
    u32 word = 0;
    const bool fetched = read_program(pc, word);
    {
        std::lock_guard guard(lock);
        if (!said.emplace(model == kind::general, pc, word).second) return;
    }
    instruction ins;
    fault why = fault::none;
    const std::string text = !fetched ? "not fetched" : decode(pc, word, false, ins, why) ? disassemble(ins, pc) : "an undefined operation code";
    std::fprintf(stderr, "[xbox-apu] the %s ran an illegal instruction at P:%04x, word %06x: %s\n",
                 model == kind::general ? "GP" : "EP", pc, word, text.c_str());
}

bool core::end_loop(fault &why) {
    engine executor{*this, cpu};
    if (executor.end_loop()) return true;
    why = executor.why != fault::none ? executor.why : fault::stack;
    return false;
}

bool core::jit_read_register(u32 code, u32 &value, fault &why) {
    engine executor{*this, cpu};
    if (executor.read_register(code, value)) return true;
    why = executor.why != fault::none ? executor.why : fault::mode;
    return false;
}

bool core::jit_write_register(u32 code, u32 value, fault &why) {
    engine executor{*this, cpu};
    if (executor.write_register(code, value)) return true;
    why = executor.why != fault::none ? executor.why : fault::mode;
    return false;
}

bool core::push_entry(u32 ssh, u32 ssl, fault &why) {
    engine executor{*this, cpu};
    if (executor.push_entry(ssh, ssl)) return true;
    why = executor.why != fault::none ? executor.why : fault::stack;
    return false;
}

bool core::return_from_interrupt(u32 &next, fault &why) {
    engine executor{*this, cpu};
    u32 ssh, ssl;
    if (!executor.pull_entry(ssh, ssl)) {
        why = executor.why != fault::none ? executor.why : fault::stack;
        return false;
    }
    next = ssh & 0xffffff;
    cpu.sr = ssl & sr_writable;
    return true;
}

bool core::pull_entry(u32 &ssh, u32 &ssl, fault &why) {
    engine executor{*this, cpu};
    if (executor.pull_entry(ssh, ssl)) return true;
    why = executor.why != fault::none ? executor.why : fault::stack;
    return false;
}
}
