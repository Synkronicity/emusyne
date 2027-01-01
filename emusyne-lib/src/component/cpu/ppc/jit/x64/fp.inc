    // ---- Scalar floating point ----
    // The host's results, in FPSCR[RN]'s mode (engine::enter); no FPSCR status bits, as in the interpreter.
    void fp_record(u32 op) {
        if (!(op & 1)) return;
        a.mov(false, RAX, at(CPU, L.fpscr));
        a.shi(SHR, false, RAX, 28);
        a.store8(crf_at(1), RAX);
        s.cr[1] = {};
    }
    void to_single(u8 d, u8 x) { a.v3(3, 0x5a, 0, x, x), a.v3(2, 0x5a, d, 0, u8{0}); }

    result floating(u32 op, op_id id, u32 index) {
        const u32 ft = FPR + f_rd(op), fa = FPR + f_ra(op), fb = FPR + f_rb(op), fc = FPR + ((op >> 6) & 31);
        const u32 ra = f_ra(op), rb = f_rb(op);
        enum { ADDF, SUBF, MULF, DIVF, SQRTF, MADD, MSUB, RES, RSQRTE } kind = ADDF;
        bool single = false, negate = false;
        switch (id) {
            case op_id::lfs: case op_id::lfsu: case op_id::lfsx: case op_id::lfsux:
            case op_id::lfd: case op_id::lfdu: case op_id::lfdx: case op_id::lfdux:
            case op_id::stfs: case op_id::stfsu: case op_id::stfsx: case op_id::stfsux:
            case op_id::stfd: case op_id::stfdu: case op_id::stfdx: case op_id::stfdux: {
                uses_fp = true;
                const bool load = id == op_id::lfs || id == op_id::lfsu || id == op_id::lfsx || id == op_id::lfsux || id == op_id::lfd ||
                                  id == op_id::lfdu || id == op_id::lfdx || id == op_id::lfdux;
                const bool is_single = id == op_id::lfs || id == op_id::lfsu || id == op_id::lfsx || id == op_id::lfsux || id == op_id::stfs ||
                                       id == op_id::stfsu || id == op_id::stfsx || id == op_id::stfsux;
                const bool update = id == op_id::lfsu || id == op_id::lfsux || id == op_id::lfdu || id == op_id::lfdux || id == op_id::stfsu ||
                                    id == op_id::stfsux || id == op_id::stfdu || id == op_id::stfdux;
                const bool indexed = (op >> 26) == 31;
                const int base = !update && ra == 0 ? -1 : static_cast<int>(ra), idx = indexed ? static_cast<int>(rb) : -1;
                const i64 disp = indexed ? 0 : f_simm(op);
                if (is_single) scalar_mode();
                if (load) {
                    const mem m = window(base, idx, disp);
                    const u8 d = vpick(ft);
                    note_site(index);
                    a.movbe_load(is_single ? 4 : 8, RAX, m);
                    if (is_single) a.vmovd_to(0, RAX), a.v3(2, 0x5a, d, 0, u8{0});
                    else a.vmovq_to(d, RAX);
                    vcommit(ft, d);
                } else {
                    const u8 x = vuse(ft);
                    const mem m = window(base, idx, disp);
                    if (is_single) a.v3(3, 0x5a, 0, x, x), a.vmovd_from(RAX, 0);
                    else a.vmovq_from(RAX, x);
                    note_site(index);
                    a.movbe_store(is_single ? 4 : 8, m, RAX);
                }
                if (update) update_base(ra, idx, disp);
                return result::done;
            }
            case op_id::stfiwx: {
                uses_fp = true;
                const u8 x = vuse(ft);
                const mem m = window(ra ? static_cast<int>(ra) : -1, static_cast<int>(rb), 0);
                a.vmovd_from(RAX, x);
                note_site(index);
                a.movbe_store(4, m, RAX);
                return result::done;
            }
            case op_id::fmr: case op_id::fneg: case op_id::fabs: case op_id::fnabs: {
                uses_fp = true;
                const u8 x = vuse(fb), d = vdef(ft);
                constexpr u64 SIGN = 1ull << 63;
                if (id == op_id::fmr) a.vcopy(d, x);
                else if (id == op_id::fneg) a.v3(1, 0x57, d, x, a.k64(SIGN));
                else if (id == op_id::fabs) a.v3(1, 0x54, d, x, a.k64(~SIGN));
                else a.v3(1, 0x56, d, x, a.k64(SIGN));
                fp_record(op);
                return result::done;
            }
            case op_id::fsel: {
                uses_fp = true;
                scalar_mode();
                const u8 x = vuse(fa), y = vuse(fb), z = vuse(fc);
                a.v3(0, 0x57, 0, 0, u8{0});
                a.v3i(3, 0xc2, 1, 0, x, 0x12); // 0 <= FRA, ordered
                a.v3a(0x4b, vdef(ft), y, z, 1 << 4);
                fp_record(op);
                return result::done;
            }
            case op_id::fadd: kind = ADDF; break;
            case op_id::fadds: kind = ADDF, single = true; break;
            case op_id::fsub: kind = SUBF; break;
            case op_id::fsubs: kind = SUBF, single = true; break;
            case op_id::fmul: kind = MULF; break;
            case op_id::fmuls: kind = MULF, single = true; break;
            case op_id::fdiv: kind = DIVF; break;
            case op_id::fdivs: kind = DIVF, single = true; break;
            case op_id::fsqrt: kind = SQRTF; break;
            case op_id::fsqrts: kind = SQRTF, single = true; break;
            case op_id::fres: kind = RES, single = true; break;
            case op_id::frsqrte: kind = RSQRTE; break;
            case op_id::fmadd: kind = MADD; break;
            case op_id::fmadds: kind = MADD, single = true; break;
            case op_id::fmsub: kind = MSUB; break;
            case op_id::fmsubs: kind = MSUB, single = true; break;
            case op_id::fnmadd: kind = MADD, negate = true; break;
            case op_id::fnmadds: kind = MADD, single = negate = true; break;
            case op_id::fnmsub: kind = MSUB, negate = true; break;
            case op_id::fnmsubs: kind = MSUB, single = negate = true; break;
            case op_id::frsp: {
                uses_fp = true;
                scalar_mode();
                const u8 x = vuse(fb);
                to_single(vdef(ft), x);
                fp_record(op);
                return result::done;
            }
            case op_id::fcfid: {
                uses_fp = true;
                scalar_mode();
                a.vmovq_from(RAX, vuse(fb));
                a.v3(0, 0x57, 0, 0, u8{0});
                a.vex(3, 1, 0x2a, true, false, vdef(ft), 0, RAX);
                fp_record(op);
                return result::done;
            }
            case op_id::fctiw: case op_id::fctiwz: case op_id::fctid: case op_id::fctidz: {
                uses_fp = true;
                scalar_mode();
                const bool word = id == op_id::fctiw || id == op_id::fctiwz, zero = id == op_id::fctiwz || id == op_id::fctidz;
                const u8 x = vuse(fb), d = vdef(ft);
                // (d may be x: written only after the slow path has read it.)
                a.vex(3, 1, zero ? 0x2c : 0x2d, true, false, RAX, 0, x);
                label &resume = make_label();
                // Out of range: saturated; a NaN the most negative, a word's with nothing above it.
                cold &c = later([this, word, x, &resume] {
                    label &nan = make_label();
                    a.vex(1, 1, 0x2e, false, false, x, 0, x);
                    a.jcc(CC_P, nan);
                    a.v3(0, 0x57, 0, 0, u8{0});
                    a.vex(1, 1, 0x2e, false, false, 0, 0, x); // 0 > x
                    a.mov_imm_flags(RAX, word ? static_cast<u64>(static_cast<i64>(INT32_MIN)) : 1ull << 63);
                    a.jcc(CC_A, resume);
                    a.mov_imm(RAX, word ? INT32_MAX : static_cast<u64>(INT64_MAX));
                    a.jmp(resume);
                    a.bind(nan);
                    a.mov_imm(RAX, word ? 0x80000000ull : 1ull << 63);
                    a.jmp(resume);
                });
                if (word) a.movsxd(RCX, RAX), a.alu(CMP, true, RCX, RAX), a.jcc(CC_NE, c.from);
                else a.alui(CMP, true, RAX, 1), a.jcc(CC_O, c.from);
                a.bind(resume);
                a.vmovq_to(d, RAX);
                fp_record(op);
                return result::done;
            }
            case op_id::fcmpu:
            case op_id::fcmpo: {
                uses_fp = true;
                touch(KEYS + fa), touch(KEYS + fb);
                s.cr[(op >> 23) & 7] = s.cr[FPCC] = {field::FCMP, 0, false, false, key(fa), key(fb)};
                return result::done;
            }
            case op_id::mffs: {
                uses_fp = true;
                settle(1u << FPCC);
                a.mov(false, RAX, at(CPU, L.fpscr));
                a.vmovd_to(vdef(ft), RAX);
                fp_record(op);
                return result::done;
            }
            // mtfsf: the fields FLM selects, VX and FEX summarised. An enable set: the interpreter's. NI changed: out after it, the
            // next chain's context by the new one. RN alone: the host's MXCSR in the new mode, and on (Far Cry 3 sets it and puts it
            // back some 40,000 times a second as it rounds, each one the chain's end before).
            case op_id::mtfsf: {
                if (!L.exit_mode || ((op >> 25) & 1) || ((op >> 16) & 1)) return result::end_before;
                uses_fp = true;
                const u32 flm = (op >> 17) & 0xff;
                u32 mask = 0;
                for (u32 i = 0; i < 8; ++i)
                    if ((flm >> (7 - i)) & 1) mask |= 0xfu << (4 * (7 - i));
                constexpr u32 VX = 1u << 29, FEX = 1u << 30, VX_ALL = 0x01f80700u, ENABLES = 0xf8u;
                settle(1u << FPCC);
                const u8 x = vuse(fb);
                a.mov(false, RCX, at(CPU, L.fpscr));
                a.vmovd_from(RAX, x);
                a.alui(AND, false, RAX, static_cast<i32>(mask));
                a.mov(false, RDX, RCX), a.alui(AND, false, RDX, static_cast<i32>(~mask));
                a.alu(OR, false, RAX, RDX);
                a.alui(AND, false, RAX, static_cast<i32>(~(VX | FEX)));
                a.testi(false, RAX, VX_ALL);
                const u32 no_vx = a.jcc8(CC_E);
                a.alui(OR, false, RAX, static_cast<i32>(VX));
                a.bind8(no_vx);
                a.mov(false, RDX, RAX), a.shi(SHR, false, RDX, 22), a.alu(AND, false, RDX, RAX);
                a.testi(false, RDX, ENABLES);
                const u32 no_fex = a.jcc8(CC_E);
                a.alui(OR, false, RAX, static_cast<i32>(FEX));
                a.bind8(no_fex);
                a.testi(false, RAX, ENABLES);
                a.jcc(CC_NE, later([this, index] { out(L.exit_interp, cia, index); }).from);
                a.store(false, at(CPU, L.fpscr), RAX);
                a.alu(XOR, false, RCX, RAX);
                fp_record(op);
                a.testi(false, RCX, 7);
                if (!L.rs_thread || !L.th_rounding) {
                    a.jcc(CC_NE, later([this, index] { out(L.exit_mode, next_address(), index + 1); }).from);
                    return result::done;
                }
                const u32 same = a.jcc8(CC_E);
                a.testi(false, RCX, 4);
                a.jcc(CC_NE, later([this, index] { out(L.exit_mode, next_address(), index + 1); }).from);
                // The thread's record of both, as engine::enter's; and the slot VMX's arithmetic goes back to it from.
                a.mov(true, RDX, at(RS, L.rs_thread));
                a.mov(false, RAX, at(CPU, L.fpscr)), a.alui(AND, false, RAX, 3);
                a.store(false, at(RDX, L.th_rounding), RAX);
                a.lea(false, RAX, at(RAX, RAX, 1, 0)); // MXCSR.RC (nearest, down, up, zero) is 3 RN (nearest, zero, up, down) modulo 4
                a.alui(AND, false, RAX, 3), a.shi(SHL, false, RAX, 13);
                a.mov(false, RCX, at(RDX, L.th_fpcr)), a.alui(AND, false, RCX, ~(3 << 13));
                a.alu(OR, false, RAX, RCX);
                a.store(true, at(RDX, L.th_fpcr), RAX);
                if (s.mxcsr_saved) a.store(false, slot(MXCSR_SLOT), RAX);
                if (!s.vmx_mode) a.vldmxcsr(at(RDX, L.th_fpcr));
                a.bind8(same);
                return result::done;
            }
            default: return result::end_before;
        }
        // Arithmetic: the host's double result, a single one rounded to single after it; a negative multiply-add's negated
        // unless a NaN.
        uses_fp = true;
        scalar_mode();
        const bool takes_a = kind != SQRTF && kind != RES && kind != RSQRTE, fused = kind == MADD || kind == MSUB;
        const u8 x = takes_a ? vuse(fa) : NOREG, y = kind != MULF ? vuse(fb) : NOREG, z = kind == MULF || fused ? vuse(fc) : NOREG;
        const u8 d = vdef(ft);
        u8 v = d;
        switch (kind) {
            case ADDF: a.v3(3, 0x58, d, x, y); break;
            case SUBF: a.v3(3, 0x5c, d, x, y); break;
            case MULF: a.v3(3, 0x59, d, x, z); break;
            case DIVF: a.v3(3, 0x5e, d, x, y); break;
            case SQRTF: a.v3(3, 0x51, d, y, y); break;
            case RES:
            case RSQRTE:
                a.vload64(0, a.k64(std::bit_cast<u64>(1.0)));
                if (kind == RSQRTE) a.v3(3, 0x51, 1, y, y), a.v3(3, 0x5e, d, 0, u8{1});
                else a.v3(3, 0x5e, d, 0, y);
                break;
            default: {
                const u32 minus = kind == MSUB ? 2 : 0;
                if (d == x) a.fma(0xa9 + minus, true, d, z, y);      // d = z * d + y
                else if (d == z) a.fma(0xa9 + minus, true, d, x, y); // d = x * d + y
                else {
                    if (d != y) a.vcopy(d, y);
                    a.fma(0xb9 + minus, true, d, x, z); // d = x * z + d
                }
            }
        }
        if (single) to_single(d, v);
        if (negate) {
            a.v3i(3, 0xc2, 1, d, d, 3);                       // a NaN's lane
            a.v3(1, 0x55, 1, 1, a.k64(1ull << 63));           // else the sign
            a.v3(1, 0x57, d, d, u8{1});
        }
        fp_record(op);
        return result::done;
    }
