#include "xbox360_wait_loop.h"

#include <algorithm>
#include <cstring>

namespace XBOX360 {

namespace {
using PPC::op_id;

// An instruction whose whole effect is on the registers compared (the GPRs, LR, CTR, CR, XER and the PC) and, through the bus,
// on RAM; or that has none here (the barriers, and the cache's hints).
bool plain(op_id id) {
    switch (id) {
    case op_id::addi: case op_id::addis: case op_id::addic: case op_id::addic_rc: case op_id::subfic: case op_id::mulli:
    case op_id::add: case op_id::addc: case op_id::adde: case op_id::addze: case op_id::addme: case op_id::subf: case op_id::subfc:
    case op_id::subfe: case op_id::subfze: case op_id::subfme: case op_id::neg: case op_id::mullw: case op_id::mulhw:
    case op_id::mulhwu: case op_id::mulld: case op_id::mulhd: case op_id::mulhdu: case op_id::divw: case op_id::divwu:
    case op_id::divd: case op_id::divdu:
    case op_id::andi_rc: case op_id::andis_rc: case op_id::ori: case op_id::oris: case op_id::xori: case op_id::xoris:
    case op_id::and_: case op_id::andc: case op_id::or_: case op_id::orc: case op_id::xor_: case op_id::nand: case op_id::nor:
    case op_id::eqv: case op_id::extsb: case op_id::extsh: case op_id::extsw: case op_id::cntlzw: case op_id::cntlzd:
    case op_id::cmpi: case op_id::cmpli: case op_id::cmp: case op_id::cmpl:
    case op_id::rlwinm: case op_id::rlwnm: case op_id::rlwimi: case op_id::rldicl: case op_id::rldicr: case op_id::rldic:
    case op_id::rldimi: case op_id::rldcl: case op_id::rldcr: case op_id::slw: case op_id::srw: case op_id::sld: case op_id::srd:
    case op_id::sraw: case op_id::srawi: case op_id::srad: case op_id::sradi:
    case op_id::b: case op_id::bc: case op_id::bclr: case op_id::bcctr:
    case op_id::crand: case op_id::crandc: case op_id::cror: case op_id::crorc: case op_id::crxor: case op_id::crnand:
    case op_id::crnor: case op_id::creqv: case op_id::mcrf: case op_id::mfcr: case op_id::mtcrf:
    case op_id::lbz: case op_id::lbzu: case op_id::lbzx: case op_id::lbzux: case op_id::lhz: case op_id::lhzu: case op_id::lhzx:
    case op_id::lhzux: case op_id::lha: case op_id::lhau: case op_id::lhax: case op_id::lhaux: case op_id::lwz: case op_id::lwzu:
    case op_id::lwzx: case op_id::lwzux: case op_id::lwa: case op_id::lwax: case op_id::lwaux: case op_id::ld: case op_id::ldu:
    case op_id::ldx: case op_id::ldux: case op_id::lhbrx: case op_id::lwbrx: case op_id::ldbrx:
    case op_id::stb: case op_id::stbu: case op_id::stbx: case op_id::stbux: case op_id::sth: case op_id::sthu: case op_id::sthx:
    case op_id::sthux: case op_id::stw: case op_id::stwu: case op_id::stwx: case op_id::stwux: case op_id::std: case op_id::stdu:
    case op_id::stdx: case op_id::stdux: case op_id::sthbrx: case op_id::stwbrx: case op_id::stdbrx:
    case op_id::sync: case op_id::eieio: case op_id::isync: case op_id::dcbt: case op_id::dcbtst:
        return true;
    default: return false;
    }
}

// May stand under a park's host call: run twice (the call's own, then again as the thread goes on from the call), it has the
// effect of once, and it neither branches nor touches memory.
bool twice(op_id id, u32 op) {
    switch (id) {
    case op_id::cmpi: case op_id::cmpli: case op_id::cmp: case op_id::cmpl: return true;
    case op_id::addi: case op_id::addis: return ((op >> 21) & 31) != ((op >> 16) & 31);
    default: return false;
    }
}

// mfspr and mtspr of the registers compared: XER (1), LR (8) and CTR (9).
bool plain_spr(u32 op) {
    const u32 spr = ((op >> 16) & 31) | ((op >> 6) & 0x3e0);
    return spr == 1 || spr == 8 || spr == 9;
}

struct state {
    u64 gpr[32], pc, lr, ctr;
    std::array<u8, 8> crf;
    u32 xer;
    void take(const PPC::regs_t &r) {
        std::memcpy(gpr, r.gpr, sizeof gpr);
        pc = r.pc, lr = r.lr, ctr = r.ctr, crf = r.crf, xer = r.xer;
    }
    [[nodiscard]] bool same(const PPC::regs_t &r) const {
        return pc == r.pc && lr == r.lr && ctr == r.ctr && xer == r.xer && crf == r.crf && !std::memcmp(gpr, r.gpr, sizeof gpr);
    }
};
} // namespace

struct wait_loop::runner {
    wait_loop &w;
    const memory &m;
    bool refused{};
    std::array<word, MOST_STORES> stores{};
    u32 stored{};
    // The pages asked for: a handful a loop.
    struct seen_page {
        u64 page{};
        u32 physical{};
        u8 how{}; // 1 read, 2 written, 4 fetched
    };
    std::array<seen_page, 12> pages{};
    u32 page_count{}, page_next{};

    bool find(u64 ea, u32 bytes, bool write, bool fetch, u32 &physical) {
        if ((ea & 0xfff) + bytes > 0x1000) return false;
        const u64 page = ea >> 12;
        const u8 how = fetch ? 4 : write ? 2 : 1;
        for (u32 n = 0; n < page_count; ++n)
            if (pages[n].page == page && pages[n].how == how) {
                physical = pages[n].physical | static_cast<u32>(ea & 0xfff);
                return true;
            }
        u32 at = 0;
        if (!m.page(m.self, ea & ~u64{0xfff}, write, fetch, at)) return false;
        seen_page &p = pages[page_next];
        page_next = (page_next + 1) % pages.size();
        page_count = std::min<u32>(page_count + 1, pages.size());
        p = {page, at, how};
        physical = at | static_cast<u32>(ea & 0xfff);
        return true;
    }
    // A word read from RAM: kept once, and one that changed since it was first read ends the look (the loop may be about to
    // go on).
    bool note(u32 physical, u32 bytes, u64 value) {
        for (u32 n = 0; n < w.count; ++n)
            if (w.words[n].physical == physical && w.words[n].bytes == bytes) return w.words[n].value == value;
        if (w.count == MOST_WORDS) return false;
        w.words[w.count++] = {physical, bytes, value};
        return true;
    }
    u64 read(u64 ea, u32 bytes) {
        u32 at = 0;
        if (refused || !find(ea, bytes, false, false, at)) return refuse();
        // Its own stores, held back, over what RAM holds (no two of them overlap: write).
        for (u32 n = 0; n < stored; ++n)
            if (stores[n].physical == at && stores[n].bytes == bytes) return stores[n].value;
        u64 value = value_at(m.ram, at, bytes);
        if (!note(at, bytes, value)) return refuse();
        for (u32 n = 0; n < stored; ++n) {
            const word &s = stores[n];
            for (u32 k = std::max(at, s.physical); k < std::min(at + bytes, s.physical + s.bytes); ++k) {
                const u32 to = 8 * (at + bytes - 1 - k), from = 8 * (s.physical + s.bytes - 1 - k);
                value = (value & ~(u64{0xff} << to)) | (((s.value >> from) & 0xff) << to);
            }
        }
        return value;
    }
    void write(u64 ea, u32 bytes, u64 value) {
        u32 at = 0;
        if (refused || !find(ea, bytes, true, false, at)) {
            refuse();
            return;
        }
        if (bytes < 8) value &= (u64{1} << (8 * bytes)) - 1;
        for (u32 n = 0; n < stored; ++n) {
            word &s = stores[n];
            if (s.physical == at && s.bytes == bytes) {
                s.value = value;
                return;
            }
            if (at < s.physical + s.bytes && s.physical < at + bytes) {
                refuse();
                return;
            }
        }
        if (stored == MOST_STORES) {
            refuse();
            return;
        }
        stores[stored++] = {at, bytes, value};
    }
    u64 refuse() {
        refused = true;
        return 0;
    }
};

bool wait_loop::look(const PPC::core &c, const memory &m, u32 most) {
    count = steps = 0;
    site = {};
    sited = 0;
    // Calls deep from where the thread stands (below 0: returned from there), and the least of the round.
    i32 depth = 0, least = 0, site_depth = 0;
    lines = 0;
    at = c.regs.pc;
    refused_at = 0;
    refused_op = 0;
    if (c.regs.reserved) return false; // between a load-and-reserve and its store
    if (!copy) copy = std::make_unique<PPC::core>();
    PPC::core &k = *copy;
    k.regs = c.regs;
    k.stopped = false;
    runner r{*this, m};
    k.mem = {};
    k.mem.ctx = &r;
    k.mem.read = [](void *ctx, u64 ea, u32 bytes) { return static_cast<runner *>(ctx)->read(ea, bytes); };
    k.mem.write = [](void *ctx, u64 ea, u32 bytes, u64 value) { static_cast<runner *>(ctx)->write(ea, bytes, value); };
    // Where the thread stands is what must come again (a helper it stands in may be called several times a round, each with
    // other registers): only there can the bytes stored be compared with what RAM holds now.
    state from;
    from.take(k.regs);
    constexpr u64 TITLE = 0x82000000;
    u64 low = ~u64{0}, low_in_title = ~u64{0};
    most = std::min(most, MOST_STEPS);
    while (steps < most) {
        const u64 here = k.regs.pc;
        u32 code = 0;
        if ((here & 3) || !r.find(here, 4, false, true, code)) {
            refused_at = here;
            return false;
        }
        low = std::min(low, here);
        if (here >= TITLE) low_in_title = std::min(low_in_title, here);
        auto op = static_cast<u32>(value_at(m.ram, code, 4));
        const PPC::op_entry *e = PPC::decode(op);
        bool call = false;
        if (e && e->id == op_id::hostcall) {
            u32 number = 0;
            const u32 under = m.displaced ? m.displaced(m.self, op, number) : 0;
            if (!under) {
                refused_at = here;
                refused_op = op;
                return false;
            }
            op = under;
            e = PPC::decode(op);
            call = true;
            sited = number + 1;
        }
        if (!e || !(plain(e->id) || ((e->id == op_id::mfspr || e->id == op_id::mtspr) && plain_spr(op)))) {
            refused_at = here;
            refused_op = op;
            return false;
        }
        least = std::min(least, depth);
        if (!call && twice(e->id, op) && (!site.found || depth < site_depth)) site = {here, code, op, true}, site_depth = depth;
        k.cia = here;
        k.regs.pc = k.next_address(here + 4);
        e->exec(k, op);
        ++steps;
        // A branch taken with LK is a call; blr taken without, a return.
        if ((e->id == op_id::b || e->id == op_id::bc || e->id == op_id::bclr || e->id == op_id::bcctr) && k.regs.pc != k.next_address(here + 4)) {
            if (op & 1) ++depth;
            else if (e->id == op_id::bclr) --depth;
        }
        if (r.refused || k.stopped) {
            refused_at = here;
            refused_op = op;
            return false;
        }
        if (k.regs.pc == from.pc && from.same(k.regs)) break;
    }
    if (!from.same(k.regs)) return false; // (the steps ran out)
    if (site.found && site_depth != least) site.found = false;
    // Round again. What it stored must be what RAM holds: then storing it again changes nothing, and those bytes are watched as
    // the ones it read are.
    for (u32 n = 0; n < r.stored; ++n) {
        const word &s = r.stores[n];
        if (value_at(m.ram, s.physical, s.bytes) != s.value || !r.note(s.physical, s.bytes, s.value)) return false;
    }
    for (u32 n = 0; n < count; ++n) lines |= line_bit(words[n].physical);
    at = low_in_title != ~u64{0} ? low_in_title : low;
    return true;
}

} // namespace XBOX360
