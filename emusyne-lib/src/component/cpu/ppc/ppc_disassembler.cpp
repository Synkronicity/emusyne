#include <cstdio>

#include "ppc.h"

// Book I's own mnemonics and operand order, without the extended mnemonics (li, mr, blr) for now.
// The record and overflow forms show as Book I writes them: add. and addo.
namespace PPC {
namespace {

i64 simm16(u32 op) { return static_cast<i16>(op & 0xffff); }
u32 uimm16(u32 op) { return op & 0xffff; }

} // namespace

void disassemble(u32 op, u64 pc, char *out, size_t out_size) {
    const op_entry *e = decode(op);
    if (!e) {
        std::snprintf(out, out_size, ".long 0x%08x", op);
        return;
    }
    const u32 d = (op >> 21) & 31, a = (op >> 16) & 31, b = (op >> 11) & 31;
    const bool rc = op & 1;
    char name[16];
    switch (e->fmt) {
        case form::xo_arith:
        case form::xo_arith1:
            std::snprintf(name, sizeof name, "%s%s%s", e->name, (op & 0x400) ? "o" : "", rc ? "." : "");
            break;
        case form::x_logical:
        case form::x_logical1:
        case form::x_shift_imm:
        case form::rlw_imm:
        case form::rlw_reg:
        case form::rld_mb:
        case form::rld_me:
        case form::rld_reg_mb:
        case form::rld_reg_me:
        case form::fp_arith:
        case form::fp_mul:
        case form::fp_madd:
        case form::fp_unary:
        case form::fp_mffs:
        case form::fp_mtfsf:
        case form::fp_mtfsfi:
        case form::fp_mtfsb:
            std::snprintf(name, sizeof name, "%s%s", e->name, rc ? "." : "");
            break;
        case form::v_cmp:
            std::snprintf(name, sizeof name, "%s%s", e->name, (op & 0x400) ? "." : "");
            break;
        case form::v128_cmp:
            std::snprintf(name, sizeof name, "%s%s", e->name, (op & 0x40) ? "." : "");
            break;
        case form::branch:
            std::snprintf(name, sizeof name, "%s%s%s", e->name, (op & 1) ? "l" : "", (op & 2) ? "a" : "");
            break;
        case form::branch_cond:
            std::snprintf(name, sizeof name, "%s%s%s", e->name, (op & 1) ? "l" : "", (op & 2) ? "a" : "");
            break;
        case form::branch_reg:
            std::snprintf(name, sizeof name, "%s%s", e->name, (op & 1) ? "l" : "");
            break;
        default:
            std::snprintf(name, sizeof name, "%s", e->name);
            break;
    }
    const u32 sh5 = ((op >> 11) & 31) | ((op & 2) << 4);
    const u32 mb6 = ((op >> 6) & 31) | (op & 0x20);
    const u32 spr = ((op >> 16) & 31) | (((op >> 11) & 31) << 5);
    switch (e->fmt) {
        case form::none:
            std::snprintf(out, out_size, "%s", name);
            break;
        case form::host_call:
            std::snprintf(out, out_size, "%-8s %u", name, op & 0x03ffffffu);
            break;
        case form::d_arith:
            std::snprintf(out, out_size, "%-8s r%u,r%u,%lld", name, d, a, static_cast<long long>(simm16(op)));
            break;
        case form::d_logical:
            std::snprintf(out, out_size, "%-8s r%u,r%u,0x%x", name, a, d, uimm16(op));
            break;
        case form::d_load:
        case form::d_store:
        case form::multiple_load:
        case form::multiple_store:
            std::snprintf(out, out_size, "%-8s r%u,%lld(r%u)", name, d, static_cast<long long>(simm16(op)), a);
            break;
        case form::ds_load:
        case form::ds_store:
            std::snprintf(out, out_size, "%-8s r%u,%lld(r%u)", name, d,
                          static_cast<long long>(static_cast<i16>(op & 0xfffc)), a);
            break;
        case form::d_cmp:
            if ((op >> 26) == 10)
                std::snprintf(out, out_size, "%-8s cr%u,%u,r%u,0x%x", name, (op >> 23) & 7, (op >> 21) & 1, a, uimm16(op));
            else
                std::snprintf(out, out_size, "%-8s cr%u,%u,r%u,%lld", name, (op >> 23) & 7, (op >> 21) & 1, a,
                              static_cast<long long>(simm16(op)));
            break;
        case form::x_cmp:
            std::snprintf(out, out_size, "%-8s cr%u,%u,r%u,r%u", name, (op >> 23) & 7, (op >> 21) & 1, a, b);
            break;
        case form::xo_arith:
            std::snprintf(out, out_size, "%-8s r%u,r%u,r%u", name, d, a, b);
            break;
        case form::xo_arith1:
            std::snprintf(out, out_size, "%-8s r%u,r%u", name, d, a);
            break;
        case form::x_logical:
            std::snprintf(out, out_size, "%-8s r%u,r%u,r%u", name, a, d, b);
            break;
        case form::x_logical1:
            std::snprintf(out, out_size, "%-8s r%u,r%u", name, a, d);
            break;
        case form::x_load:
        case form::x_store:
            std::snprintf(out, out_size, "%-8s r%u,r%u,r%u", name, d, a, b);
            break;
        case form::x_cache:
            std::snprintf(out, out_size, "%-8s r%u,r%u", (op >> 1 & 0x3ff) == 1014 && (op & (1u << 21)) ? "dcbz128" : name, a, b);
            break;
        case form::x_shift_imm:
            std::snprintf(out, out_size, "%-8s r%u,r%u,%u", name, a, d, (op >> 26) == 31 && ((op >> 2) & 0x1ff) == 413 ? sh5 : b);
            break;
        case form::rlw_imm:
            std::snprintf(out, out_size, "%-8s r%u,r%u,%u,%u,%u", name, a, d, b, (op >> 6) & 31, (op >> 1) & 31);
            break;
        case form::rlw_reg:
            std::snprintf(out, out_size, "%-8s r%u,r%u,r%u,%u,%u", name, a, d, b, (op >> 6) & 31, (op >> 1) & 31);
            break;
        case form::rld_mb:
        case form::rld_me:
            std::snprintf(out, out_size, "%-8s r%u,r%u,%u,%u", name, a, d, sh5, mb6);
            break;
        case form::rld_reg_mb:
        case form::rld_reg_me:
            std::snprintf(out, out_size, "%-8s r%u,r%u,r%u,%u", name, a, d, b, mb6);
            break;
        case form::branch: {
            const i64 li = static_cast<i32>((op & 0x03fffffc) << 6) >> 6;
            const u64 target = (op & 2) ? static_cast<u64>(li) : pc + static_cast<u64>(li);
            std::snprintf(out, out_size, "%-8s 0x%llx", name, static_cast<unsigned long long>(target));
            break;
        }
        case form::branch_cond: {
            const i64 bd = static_cast<i16>(op & 0xfffc);
            const u64 target = (op & 2) ? static_cast<u64>(bd) : pc + static_cast<u64>(bd);
            std::snprintf(out, out_size, "%-8s %u,%u,0x%llx", name, d, a, static_cast<unsigned long long>(target));
            break;
        }
        case form::branch_reg:
            std::snprintf(out, out_size, "%-8s %u,%u", name, d, a);
            break;
        case form::cr_logical:
            std::snprintf(out, out_size, "%-8s %u,%u,%u", name, d, a, b);
            break;
        case form::cr_field:
            std::snprintf(out, out_size, "%-8s cr%u,cr%u", name, (op >> 23) & 7, (op >> 18) & 7);
            break;
        case form::mfcr:
            std::snprintf(out, out_size, "%-8s r%u", (op & (1u << 20)) ? "mfocrf" : name, d);
            break;
        case form::mtcrf:
            std::snprintf(out, out_size, "%-8s 0x%02x,r%u", (op & (1u << 20)) ? "mtocrf" : name, (op >> 12) & 0xff, d);
            break;
        case form::spr_read:
            std::snprintf(out, out_size, "%-8s r%u,%u", name, d, spr);
            break;
        case form::spr_write:
            std::snprintf(out, out_size, "%-8s %u,r%u", name, spr, d);
            break;
        case form::msr_read:
            std::snprintf(out, out_size, "%-8s r%u", name, d);
            break;
        case form::msr_write:
            std::snprintf(out, out_size, "%-8s r%u,%u", name, d, (op >> 16) & 1);
            break;
        case form::trap_reg:
            std::snprintf(out, out_size, "%-8s %u,r%u,r%u", name, d, a, b);
            break;
        case form::trap_imm:
            std::snprintf(out, out_size, "%-8s %u,r%u,%lld", name, d, a, static_cast<long long>(simm16(op)));
            break;
        case form::tlb_inval:
            std::snprintf(out, out_size, "%-8s r%u,%u", name, b, (op >> 21) & 1);
            break;
        case form::slb_write:
        case form::slb_read:
            std::snprintf(out, out_size, "%-8s r%u,r%u", name, d, b);
            break;
        case form::slb_inval:
            std::snprintf(out, out_size, "%-8s r%u", name, b);
            break;
        case form::fp_arith:
            std::snprintf(out, out_size, "%-8s f%u,f%u,f%u", name, d, a, b);
            break;
        case form::fp_mul:
            std::snprintf(out, out_size, "%-8s f%u,f%u,f%u", name, d, a, (op >> 6) & 31);
            break;
        case form::fp_madd:
            std::snprintf(out, out_size, "%-8s f%u,f%u,f%u,f%u", name, d, a, (op >> 6) & 31, b);
            break;
        case form::fp_unary:
            std::snprintf(out, out_size, "%-8s f%u,f%u", name, d, b);
            break;
        case form::fp_cmp:
            std::snprintf(out, out_size, "%-8s cr%u,f%u,f%u", name, (op >> 23) & 7, a, b);
            break;
        case form::fp_load:
        case form::fp_store:
            std::snprintf(out, out_size, "%-8s f%u,%lld(r%u)", name, d, static_cast<long long>(simm16(op)), a);
            break;
        case form::fp_load_x:
        case form::fp_store_x:
            std::snprintf(out, out_size, "%-8s f%u,r%u,r%u", name, d, a, b);
            break;
        case form::fp_mffs:
            std::snprintf(out, out_size, "%-8s f%u", name, d);
            break;
        case form::fp_mtfsf:
            std::snprintf(out, out_size, "%-8s 0x%02x,f%u", name, (op >> 17) & 0xff, b);
            break;
        case form::fp_mtfsfi:
            std::snprintf(out, out_size, "%-8s cr%u,%u", name, (op >> 23) & 7, (op >> 12) & 0xf);
            break;
        case form::fp_mtfsb:
            std::snprintf(out, out_size, "%-8s %u", name, d);
            break;
        // The vector unit. VMX128's register numbers are split across the word.
        case form::v_3:
        case form::v_cmp:
            std::snprintf(out, out_size, "%-8s v%u,v%u,v%u", name, d, a, b);
            break;
        case form::v_2:
            std::snprintf(out, out_size, "%-8s v%u,v%u", name, d, b);
            break;
        case form::v_uimm:
            std::snprintf(out, out_size, "%-8s v%u,v%u,%u", name, d, b, a);
            break;
        case form::v_simm:
            std::snprintf(out, out_size, "%-8s v%u,%d", name, d, static_cast<int>(a << 27) >> 27);
            break;
        case form::v_d:
            std::snprintf(out, out_size, "%-8s v%u", name, d);
            break;
        case form::v_b:
            std::snprintf(out, out_size, "%-8s v%u", name, b);
            break;
        case form::v_4:
            std::snprintf(out, out_size, "%-8s v%u,v%u,v%u,v%u", name, d, a, b, (op >> 6) & 31);
            break;
        case form::v_sh:
            std::snprintf(out, out_size, "%-8s v%u,v%u,v%u,%u", name, d, a, b, (op >> 6) & 15);
            break;
        case form::v_load:
        case form::v_store:
            std::snprintf(out, out_size, "%-8s v%u,r%u,r%u", name, d, a, b);
            break;
        default: {
            const u32 d128 = d | (((op >> 2) & 3) << 5), b128 = b | ((op & 3) << 5);
            const u32 a128 = a | (((op >> 5) & 1) << 5) | (((op >> 10) & 1) << 6);
            switch (e->fmt) {
                case form::v128_3:
                case form::v128_cmp:
                    std::snprintf(out, out_size, "%-8s v%u,v%u,v%u", name, d128, a128, b128);
                    break;
                case form::v128_2:
                    std::snprintf(out, out_size, "%-8s v%u,v%u", name, d128, b128);
                    break;
                case form::v128_mem:
                    std::snprintf(out, out_size, "%-8s v%u,r%u,r%u", name, d128, a, b);
                    break;
                case form::v128_uimm:
                    std::snprintf(out, out_size, "%-8s v%u,v%u,%u", name, d128, b128, a);
                    break;
                case form::v128_simm:
                    std::snprintf(out, out_size, "%-8s v%u,%d", name, d128, static_cast<int>(a << 27) >> 27);
                    break;
                case form::v128_perm:
                    std::snprintf(out, out_size, "%-8s v%u,v%u,v%u,v%u", name, d128, a128, b128, (op >> 6) & 7);
                    break;
                case form::v128_sh:
                    std::snprintf(out, out_size, "%-8s v%u,v%u,v%u,%u", name, d128, a128, b128, (op >> 6) & 15);
                    break;
                case form::v128_permwi:
                    std::snprintf(out, out_size, "%-8s v%u,v%u,0x%02x", name, d128, b128, a | (((op >> 6) & 7) << 5));
                    break;
                case form::v128_imm_z:
                    std::snprintf(out, out_size, "%-8s v%u,v%u,%u,%u", name, d128, b128, a, (op >> 6) & 3);
                    break;
                default:
                    break;
            }
            break;
        }
    }
}

} // namespace PPC
