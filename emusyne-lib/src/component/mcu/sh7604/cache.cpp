#include "sh7604.h"

namespace SH7604 {

static u32 scatter(u32 mask, u32 v)
{
    u32 r = 0;
    u32 b = 0;
    for (u32 m = mask; m; m &= m - 1) {
        u32 lowbit = m & (~m + 1);
        if (v & (1u << b)) r |= lowbit;
        b++;
    }
    return r;
}

static u64 extract(u32 lw, u8 sz, u32 byteoff)
{
    if (sz == 4) return lw;
    if (sz == 2) return (byteoff & 2) ? (lw & 0xFFFF) : (lw >> 16);
    u32 shift = 24 - 8 * (byteoff & 3);
    return (lw >> shift) & 0xFF;
}

static u32 insert(u32 lw, u64 val, u8 sz, u32 byteoff)
{
    if (sz == 4) return static_cast<u32>(val);
    if (sz == 2) {
        if (byteoff & 2) return (lw & 0xFFFF0000) | (static_cast<u32>(val) & 0xFFFF);
        return (lw & 0x0000FFFF) | (static_cast<u32>(val) << 16);
    }
    u32 shift = 24 - 8 * (byteoff & 3);
    return (lw & ~(0xFFu << shift)) | ((static_cast<u32>(val) & 0xFF) << shift);
}

void CACHE::reset()
{
    CCR.u = 0;

    for (u32 i = 0; i < 64; i++) lru_select[i] = WAYS;
    static constexpr u8 BASE[WAYS] = {0x38, 0x06, 0x01, 0x00};
    for (u32 way = 0; way < WAYS; way++) {
        for (u32 i = 0; i < 8; i++) {
            lru_select[BASE[way] | scatter(LRU_AND[way], i)] = static_cast<u8>(way);
        }
    }

    rebuild_masks();
    purge_all();
}

void CACHE::rebuild_masks()
{
    replace_and = CCR.TW ? 0x01 : 0x3F;
    replace_or[0] = CCR.OD ? 0xFF : 0x00;
    replace_or[1] = CCR.ID ? 0xFF : 0x00;
}

void CACHE::purge_all()
{
    gen++;
    for (u32 e = 0; e < ENTRIES; e++) {
        for (u32 w = 0; w < WAYS; w++)
            tag[e][w] = 0;
        lru[e] = 0;
    }
    cpu->set_current_ins_ends_block();
}

u32 CACHE::select_way(u32 entry, u32 addr, bool is_fetch)
{
    u32 way = lru_select[lru[entry] & replace_and] | replace_or[is_fetch ? 1 : 0];
    if (way < WAYS) { tag[entry][way] = tag_word_of(addr); gen++; }
    return way;
}

void CACHE::update_lru(u32 entry, u32 way)
{
    lru[entry] &= LRU_AND[way];
    lru[entry] |= LRU_OR[way];
}

void CACHE::fill(u32 way, u32 entry, u32 addr, bool is_fetch)
{
    u32 base = addr & ~0xF;
    bool ok = true;
    gen++;
    for (u32 i = 0; i < LONGS; i++) {
        line[entry][way][i] = static_cast<u32>(bus_read(bus_ptr, base + i * 4, 4, &ok));
    }
    cpu->charge_bus(base, is_fetch ? BUS_IFILL : BUS_FILL, 0);
    cpu->set_current_ins_ends_block();
    blk[entry][way].valid = 0;
}

static void mark_delay_loops(line_block &b)
{
    for (u32 j = 1; j < 8; j++) {
        const u16 op = b.op[j].opcode;
        if ((op & 0xFF00) != 0x8B00) continue; // bf disp
        const i32 t = static_cast<i32>(j) + 2 + static_cast<i8>(op & 0xFF);
        if (t >= -8 && t < 0) {
            b.op[j].exec = &core::step_dloop_x;
            b.op[j].imm = static_cast<u16>((t + 8) | j << 4);
            continue;
        }
        if (t < 0 || t >= static_cast<i32>(j)) continue;
        i32 rn = -1;
        bool ok = true;
        for (u32 k = static_cast<u32>(t); k < j && ok; k++) {
            const u16 o = b.op[k].opcode;
            if (o == 0x0009) continue; // nop
            if ((o & 0xF0FF) == 0x4010 && rn < 0) rn = (o >> 8) & 0xF; // dt Rn
            else ok = false;
        }
        if (!ok || rn < 0) continue;
        b.op[j].exec = &core::step_dloop;
        b.op[j].imm = static_cast<u16>(rn << 8 | (j - static_cast<u32>(t)));
    }
}

void CACHE::compile_block(u32 entry, u32 way)
{
    line_block &b = blk[entry][way];
    const u32 *lw = line[entry][way];
    for (u32 j = 0; j < 8; j++) {
        u32 w = lw[j >> 1];
        u16 op = (j & 1) ? static_cast<u16>(w & 0xFFFF) : static_cast<u16>(w >> 16);
        b.op[j] = decoded[0][op];
        b.op[j].exec = step_exec[op];
        b.cyc[j] = cycle_states[op];
        b.hz[j] = hazard_flags[op];
        b.ra[j] = ra_class[op];
    }
    mark_delay_loops(b);
    b.valid = 1;
}

void CACHE::drop_blocks()
{
    for (auto &e : blk)
        for (auto &b : e) b.valid = 0;
    gen++;
}

line_block *CACHE::fetch_block(u32 addr)
{
    if (!CCR.CE) return nullptr;
    u32 entry = entry_of(addr);
    u32 way = find_way(entry, addr);
    if (way >= WAYS) {
        way = select_way(entry, addr, true);
        if (way >= WAYS) return nullptr;
        fill(way, entry, addr, true);
    }
    update_lru(entry, way);
    cpu->cur_lru = &lru[entry];
    cpu->cur_lru_and = LRU_AND[way];
    cpu->cur_lru_or = LRU_OR[way];
    line_block &b = blk[entry][way];
    if (!b.valid) compile_block(entry, way);
    return &b;
}

u64 CACHE::read(u32 addr, u8 sz, bool is_fetch, bool *success)
{
    if (!CCR.CE) return bus_read(bus_ptr, addr, sz, success);

    u32 entry = entry_of(addr);
    u32 lwidx = (addr >> 2) & 3;
    u32 byteoff = addr & 3;

    u32 way = find_way(entry, addr);
    if (way >= WAYS) {
        way = select_way(entry, addr, is_fetch);
        if (way >= WAYS) {
            return bus_read(bus_ptr, addr, sz, success);
        }
        fill(way, entry, addr, is_fetch);
    }

    update_lru(entry, way);
    return extract(line[entry][way][lwidx], sz, byteoff);
}

void CACHE::write(u32 addr, u8 sz, u64 val, bool *success)
{
    bus_write(bus_ptr, addr, sz, val, success);

    if (!CCR.CE) return;

    u32 entry = entry_of(addr);
    u32 way = find_way(entry, addr);
    if (way >= WAYS) return;

    u32 lwidx = (addr >> 2) & 3;
    u32 byteoff = addr & 3;
    u32 &lw = line[entry][way][lwidx];
    lw = insert(lw, val, sz, byteoff);
    update_lru(entry, way);
    blk[entry][way].valid = 0;
    gen++;
}

u8 CACHE::read_ccr() const
{
    return CCR.u & 0xCF;
}

void CACHE::write_ccr(u8 val)
{
    // tag comparison stays 4-way even in two-way mode; software must zeroize ways 0/1 itself
    CCR.u = val & 0xDF;
    gen++;
    rebuild_masks();
    cpu->set_current_ins_ends_block();
    if (CCR.CP) {
        purge_all();
        CCR.CP = 0;
    }
}

void CACHE::purge_assoc(u32 addr)
{
    u32 entry = entry_of(addr);
    u32 want = tag_addr_of(addr);
    gen++;
    for (u32 w = 0; w < WAYS; w++) {
        if (((tag[entry][w] >> 10) & 0x7FFFF) == want) tag[entry][w] &= ~0x4;
    }
    cpu->set_current_ins_ends_block();
}

u64 CACHE::addr_array_read(u32 addr, u8)
{
    u32 entry = entry_of(addr);
    u32 way = CCR.Wn;
    return tag[entry][way] | (static_cast<u32>(lru[entry]) << 4);
}

void CACHE::addr_array_write(u32 addr, u8, u64 val)
{
    u32 entry = entry_of(addr);
    u32 way = CCR.Wn;
    tag[entry][way] = addr & 0x1FFFFC04;
    lru[entry] = (static_cast<u32>(val) >> 4) & 0x3F;
    gen++;
    cpu->set_current_ins_ends_block();
}

u64 CACHE::data_array_read(u32 addr, u8 sz)
{
    u32 way = (addr >> 10) & 3;
    u32 entry = entry_of(addr);
    u32 lwidx = (addr >> 2) & 3;
    return extract(line[entry][way][lwidx], sz, addr & 3);
}

void CACHE::data_array_write(u32 addr, u8 sz, u64 val)
{
    u32 way = (addr >> 10) & 3;
    u32 entry = entry_of(addr);
    u32 lwidx = (addr >> 2) & 3;
    u32 &lw = line[entry][way][lwidx];
    lw = insert(lw, val, sz, addr & 3);
    blk[entry][way].valid = 0;
    gen++;
}

}
