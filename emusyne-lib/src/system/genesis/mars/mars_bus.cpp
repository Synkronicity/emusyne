#include "mars.h"
#include "../genesis_bus.h"
#include "helpers/multisize_memaccess.h"

namespace genesis {


template<u8 sz>
static void fb_write(u8 *fb128k, u32 off, u64 val, bool overwrite)
{
    if (overwrite) {
        for (u8 i = 0; i < sz; i++) {
            u8 b = static_cast<u8>(val >> (8 * (sz - 1 - i)));
            if (b) fb128k[(off + i) & 0x1FFFF] = b;
        }
        return;
    }
    if constexpr (sz == 1) {
        if (val & 0xFF) fb128k[off & 0x1FFFF] = static_cast<u8>(val);
    } else {
        for (u8 i = 0; i < sz; i++)
            fb128k[(off + i) & 0x1FFFF] = static_cast<u8>(val >> (8 * (sz - 1 - i)));
    }
}


static u64 rd_cart(const CART &cart, u32 rom_off, u8 sz)
{
    if (cart.ROM.size == 0) return 0;
    const u8 *base = static_cast<const u8 *>(cart.ROM.ptr);
    u64 v = 0;
    for (u8 i = 0; i < sz; i++)
        v = (v << 8) | base[(rom_off + i) % cart.ROM.size];
    return v;
}

static void wr_cart(CART &cart, u32 rom_off, u64 val, u8 sz)
{
    if (cart.ROM.size == 0) return;
    auto *base = static_cast<u8 *>(cart.ROM.ptr);
    for (u8 i = 0; i < sz; i++)
        base[(rom_off + i) % cart.ROM.size] = static_cast<u8>(val >> (8 * (sz - 1 - i)));
}

// SH2 CS0 is a 4MB mirror of the same cart address decode the 68K sees at $000000-$3FFFFF,
// so it must apply the same Extended-SSF 512K-bank indirection.
static u32 cs0_bank(const CART &cart, u32 off)
{
    return (off & 0x7FFFF) + cart.bank_offset[(off >> 19) & 7];
}

template<u8 sz, bool do_debug>
u64 MARS::sh2_rd_thunk(void *p, u32 a, bool *ok)
{
    auto *pt = static_cast<sh2_port *>(p);
    return pt->mars->sh2_read<sz, do_debug>(a, pt->master, ok);
}

template<u8 sz, bool do_debug>
void MARS::sh2_wr_thunk(void *p, u32 a, u64 v, bool *ok)
{
    auto *pt = static_cast<sh2_port *>(p);
    pt->mars->sh2_write<sz, do_debug>(a, v, pt->master, ok);
}

void MARS::fill_memaccess(SH7604::memaccess_t &m, sh2_port *port)
{
    m.ptr = port;
    m.read8 = &sh2_rd_thunk<1, false>;
    m.read16 = &sh2_rd_thunk<2, false>;
    m.read32 = &sh2_rd_thunk<4, false>;
    m.read8_debug = &sh2_rd_thunk<1, true>;
    m.read16_debug = &sh2_rd_thunk<2, true>;
    m.read32_debug = &sh2_rd_thunk<4, true>;
    m.write8 = &sh2_wr_thunk<1, false>;
    m.write16 = &sh2_wr_thunk<2, false>;
    m.write32 = &sh2_wr_thunk<4, false>;
    m.write8_debug = &sh2_wr_thunk<1, true>;
    m.write16_debug = &sh2_wr_thunk<2, true>;
    m.write32_debug = &sh2_wr_thunk<4, true>;
    m.access_cost = &sh2_access_cost;
}

void MARS::wire_sh2_bus()
{
    port_m = {this, true};
    port_s = {this, false};

    SH7604::memaccess_t am{};
    fill_memaccess(am, &port_m);
    msh2.give_memaccess(&am);

    SH7604::memaccess_t as{};
    fill_memaccess(as, &port_s);
    ssh2.give_memaccess(&as);
}

template<u8 sz, bool do_debug>
u64 MARS::sh2_read(u32 phys, bool master, bool *success)
{
    const u32 idx = master ? 0 : 1;

    if (phys < 0x00004000) {
        if (master) return cRT_be<sz>(bios_m, phys & 0x7FF);
        return cRT_be<sz>(bios_s, phys & 0x3FF);
    }
    if (phys >= 0x00004000 && phys < 0x00004040)
        return sys_read_sh2(phys - 0x00004000, sz, idx, success);

    if (phys >= 0x00004100 && phys < 0x00004110) {
        if (!sys.fm) return (sz == 4) ? 0xFFFFFFFF : (sz == 2 ? 0xFFFF : 0xFF);
        const u32 off = (phys - 0x00004100) & 0xE;
        const bool eb = fen_ext_busy(sh2_time_u(idx));
        u16 w = vdp.reg_read(off, 0, eb);
        if constexpr (sz == 2) return w;
        else if constexpr (sz == 4) return (static_cast<u32>(w) << 16) | vdp.reg_read((off + 2) & 0xE, 0, eb);
        else return (phys & 1) ? (w & 0xFF) : (w >> 8);
    }
    if (phys >= 0x00004200 && phys < 0x00004400) {
        if (!sys.fm) return (sz == 4) ? 0xFFFFFFFF : (sz == 2 ? 0xFFFF : 0xFF);
        if constexpr (sz == 2) return vdp.cram[(phys >> 1) & 0xFF];
        else return 0;
    }
    if (phys >= 0x02000000 && phys < 0x02400000) {
        u32 sram_off;
        if (gen->cart.ssf_bank31_hit(phys - 0x02000000, sram_off))
            return cRT_be<sz>(gen->cart.ssf_sram31->data, sram_off);
        u64 v = rd_cart(gen->cart, cs0_bank(gen->cart, phys - 0x02000000), sz);
        if (sys.dreq_rv) {
            auto &sh = master ? msh2 : ssh2;
            sh.rv_stall = true;
            sh.set_current_ins_ends_block();
        }
        return v;
    }
    if (phys >= 0x04000000 && phys < 0x04040000) {
        if (!sys.fm) return (sz == 4) ? 0xFFFFFFFF : (sz == 2 ? 0xFFFF : 0xFF);
        u32 back = vdp.fb_display ^ 1;
        return cRT_be<sz>(fb[back], phys & 0x1FFFF);
    }
    if (phys >= 0x06000000 && phys < 0x06040000)
        return cRT_be<sz>(sdram, phys & 0x3FFFF);

    *success = false;
    return 0;
}

template<u8 sz, bool do_debug>
void MARS::sh2_write(u32 phys, u64 val, bool master, bool *success)
{
    const u32 idx = master ? 0 : 1;

    if (phys >= 0x00004000 && phys < 0x00004040) {
        sys_write_sh2(phys - 0x00004000, sz, val, idx, success);
        return;
    }
    if (phys >= 0x00004100 && phys < 0x00004110) {
        bool fill = false;
        if constexpr (sz == 1) {
            u32 off = (phys - 0x00004100) & 0xE;
            u16 b = static_cast<u16>(val & 0xFF);
            fill = (phys & 1) ? vdp.reg_write(off, b, 0x00FF)
                               : vdp.reg_write(off, static_cast<u16>(b << 8), 0xFF00);
        } else if constexpr (sz == 4) {
            u32 off = (phys - 0x00004100) & 0xC;
            bool f1 = vdp.reg_write(off, static_cast<u16>(val >> 16), 0xFFFF);
            bool f2 = vdp.reg_write(off + 2, static_cast<u16>(val), 0xFFFF);
            fill = f1 || f2;
        } else {
            fill = vdp.reg_write((phys - 0x00004100) & 0xE, static_cast<u16>(val), 0xFFFF);
        }
        if (fill) do_autofill(sh2_time_u(idx));
        return;
    }
    if (phys >= 0x00004200 && phys < 0x00004400) {
        u16 &c = vdp.cram[(phys >> 1) & 0xFF];
        if constexpr (sz == 2) c = static_cast<u16>(val);
        else if constexpr (sz == 1) c = (phys & 1) ? static_cast<u16>((c & 0xFF00) | (val & 0xFF))
                                                    : static_cast<u16>((c & 0x00FF) | ((val & 0xFF) << 8));
        else {
            vdp.cram[(phys >> 1) & 0xFF] = static_cast<u16>(val >> 16);
            vdp.cram[((phys >> 1) + 1) & 0xFF] = static_cast<u16>(val);
        }
        return;
    }
    if (phys >= 0x04000000 && phys < 0x04040000) {
        fb_write<sz>(fb[vdp.fb_display ^ 1], phys & 0x1FFFF, val, phys >= 0x04020000);
        return;
    }
    if (phys >= 0x06000000 && phys < 0x06040000) {
        cWT_be<sz>(sdram, phys & 0x3FFFF, val);
        return;
    }
    if (phys >= 0x02000000 && phys < 0x02400000) {
        // Everdrive Extended-SSF: bank 31's upper 256K is battery SRAM regardless of the W bit,
        // visible to the SH2s through the same CS0 mirror as the 68K's ROM window.
        u32 sram_off;
        if (gen->cart.ssf_bank31_hit(phys - 0x02000000, sram_off)) {
            cWT_be<sz>(gen->cart.ssf_sram31->data, sram_off, val);
            gen->cart.ssf_sram31->dirty = true;
            return;
        }
        // CTRL0.W: banked ROM space doubles as writable RAM.
        if (gen->cart.kind == sc_ssf && gen->cart.ssf_rom_writable)
            wr_cart(gen->cart, cs0_bank(gen->cart, phys - 0x02000000), val, sz);
        return;
    }
    if (phys < 0x00004000) return;
    *success = false;
}

bool MARS::m68k_claims(u32 addr) const
{
    if (sys.aden && have_bios && addr < 0x100) return true;
    if (addr >= 0xA130EC && addr <= 0xA130EF) return true;
    if (addr >= 0x840000 && addr < 0xA00000) return true;
    if (addr >= 0xA15100 && addr < 0xA15400) return true;
    return false;
}

u16 MARS::m68k_read(u32 addr, u16 old, u16, bool)
{
    if (sys.aden && have_bios && addr < 0x100) {
        if (addr == 0x70) return static_cast<u16>(vector_l4 >> 16);
        if (addr == 0x72) return static_cast<u16>(vector_l4 & 0xFFFF);
        return static_cast<u16>(cRT_be<2>(bios_68k, addr & 0xFF));
    }
    if (addr >= 0xA130EC && addr <= 0xA130EF) {
        static const u8 id[4] = {'M', 'A', 'R', 'S'};
        u32 o = addr & 3;
        return static_cast<u16>((id[o] << 8) | id[(o + 1) & 3]);
    }
    if (addr >= 0xA15100 && addr < 0xA15400) {
        if (addr < 0xA15140) return sys_word_read_md(addr - 0xA15100);
        if (addr >= 0xA15180 && addr < 0xA15190) return vdp.reg_read(addr - 0xA15180, old, fen_ext_busy(gen->scheduler.current_time() * SH7604::BUS_MCLK));
        if (addr >= 0xA15200) return vdp.cram[(addr >> 1) & 0xFF];
        return old;
    }
    if (addr >= 0x840000 && addr < 0x880000) {
        u32 back = vdp.fb_display ^ 1;
        return static_cast<u16>(cRT_be<2>(fb[back], addr & 0x1FFFF));
    }
    if (addr >= 0x880000 && addr < 0x900000)
        return sys.dreq_rv ? old : static_cast<u16>(rd_cart(gen->cart, addr - 0x880000, 2));
    if (addr >= 0x900000 && addr < 0xA00000)
        return sys.dreq_rv ? old : static_cast<u16>(rd_cart(gen->cart, (sys.bank << 20) | (addr & 0xFFFFF), 2));
    return old;
}

void MARS::m68k_write(u32 addr, u16 val, u16 mask)
{
    if (sys.aden && (addr == 0x70 || addr == 0x72)) {
        if (addr == 0x70) vector_l4 = (vector_l4 & ~(static_cast<u32>(mask) << 16)) | (static_cast<u32>(val & mask) << 16);
        else vector_l4 = (vector_l4 & ~static_cast<u32>(mask)) | static_cast<u32>(val & mask);
        return;
    }
    if (addr >= 0xA15100 && addr < 0xA15400) {
        if (addr < 0xA15140) {
            u32 off = (addr - 0xA15100) & ~1;
            u16 cur = sys_word_read_md(off);
            sys_word_write_md(off, (cur & ~mask) | (val & mask));
        } else if (addr >= 0xA15180 && addr < 0xA15190) {
            if (!sys.fm && vdp.reg_write(addr - 0xA15180, val, mask)) do_autofill(gen->scheduler.current_time() * SH7604::BUS_MCLK);
        } else if (addr >= 0xA15200) {
            if (!sys.fm) {
                u16 &c = vdp.cram[(addr >> 1) & 0xFF];
                c = (c & ~mask) | (val & mask);
            }
        }
        return;
    }
    if (addr >= 0x840000 && addr < 0x880000) {
        u8 *p = &fb[vdp.fb_display ^ 1][addr & 0x1FFFF];
        u8 hi = static_cast<u8>(val >> 8), lo = static_cast<u8>(val);
        bool overwrite = addr >= 0x860000;
        bool both = (mask & 0xFF00) && (mask & 0x00FF);
        if (both && !overwrite) {
            p[0] = hi; p[1] = lo;
        } else {
            if ((mask & 0xFF00) && hi) p[0] = hi;
            if ((mask & 0x00FF) && lo) p[1] = lo;
        }
        return;
    }
}

void MARS::do_autofill(u64 now_u)
{
    const u32 len = vdp.autofill(fb[vdp.fb_display ^ 1]);
    // FEN-observed busy window: 7+3L Sclk fill + assert/clear latency
    fb_fill_done = now_u + (28 + 3 * static_cast<u64>(len)) * SH7604::BUS_U;
}

// FEN sources outside the VDP register file, evaluated on the reader's own
// clock: the free-running FB DRAM refresh pulse (~72 of every ~2131 mclk --
// NOT per-scanline as Sega's doc claims; v4 photo rows 28/29: duty 141/4096,
// edge period 913.4 Sclk) and the autofill busy window.
bool MARS::fen_ext_busy(u64 now_u) const
{
    // free-running FB DRAM refresh: ~68 MCLK pulse every ~2131 MCLK, plus the autofill busy window.
    return now_u % (2131 * SH7604::BUS_MCLK) < 68 * SH7604::BUS_MCLK || now_u < fb_fill_done;
}

} // namespace genesis
