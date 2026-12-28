// A function's hot code as basic blocks with the ways between them, for a compiler that makes one piece of native code of it: its
// branches jumps inside that code, registers kept over them. Found from the code words alone, by whoever reads them: nothing here
// asks the engine, an emitter or the machine.
//
// In a unit: from its start both sides of every conditional branch and the target of every other branch, where that code has run,
// up to the limits. Not in it: a branch to below the start or to where another function starts (a call at the end, made by a
// jump), and any branch by a register. A call ends its block, and the unit there; with limits::after_calls where it comes back to is
// a block of the unit too, and a way in as the start is. There are no other ways in.
//
// With limits::callee_instructions a small function is folded in: its blocks copied, once for each place that calls it or jumps to
// it, so that an address may stand in a unit more than once (block::by). At a call only one that leaves LR alone, calls nothing and
// ends by its returns alone: they are then ways to the block after the call. One jumped to returns out of the unit, as ever.
#ifndef EMUSYNE_PPC_REGION_H
#define EMUSYNE_PPC_REGION_H

#include <algorithm>
#include <iterator>
#include <queue>
#include <vector>

#include "helpers/int.h"
#include "ppc_jit.h"

namespace PPC::jit::region {

// Guest registers as bits. `g` by the fault sites' keys (site::KEY_CR and on): GPRs 0-31, the CR's fields 32-39, LR, CTR, XER (but
// CA) and CA; the FPRs; the VRs.
struct registers {
    static constexpr u32 CR = 32, LR = 40, CTR = 41, XER = 42, CA = 43, KEYS = 44;
    u64 g{};
    u32 f{};
    u64 v[2]{};
    registers &operator|=(const registers &o) { return g |= o.g, f |= o.f, v[0] |= o.v[0], v[1] |= o.v[1], *this; }
    [[nodiscard]] registers without(const registers &o) const { return {g & ~o.g, f & ~o.f, {v[0] & ~o.v[0], v[1] & ~o.v[1]}}; }
    bool operator==(const registers &) const = default;
    static constexpr registers all() { return {(u64{1} << KEYS) - 1, ~0u, {~u64{0}, ~u64{0}}}; }
};
// What an instruction reads (too much, where it is not known closely), what it writes whole whatever it finds, and what it may write
// at all. An instruction not known here reads and may write everything.
struct effects {
    registers reads, kills, writes;
};

inline effects effects_of(u32 op) {
    using R = registers;
    const auto r = [](u32 n) { return u64{1} << n; };
    const u32 d = (op >> 21) & 31, a = (op >> 16) & 31, b = (op >> 11) & 31, c = (op >> 6) & 31, primary = op >> 26;
    const u64 a0 = a ? r(a) : 0;
    const effects unknown{R::all(), {}, R::all()};
    // Reads, and writes that are whole. `rc`: with CR0, whose SO is XER's.
    const auto g = [](u64 reads, u64 kills) { return effects{{reads}, {kills}, {kills}}; };
    const auto record = [&](effects e, bool rc) {
        if (rc) e.reads.g |= r(R::XER), e.kills.g |= r(R::CR), e.writes.g |= r(R::CR);
        return e;
    };
    const auto rc = [&](u64 reads, u64 kills) { return record(g(reads, kills), op & 1); };
    const auto arithmetic = [&](u64 reads, u64 kills) {
        effects e = rc(reads, kills);
        if (op & 0x400) e.reads.g |= r(R::XER), e.writes.g |= r(R::XER); // (OE: SO stays set)
        return e;
    };
    const auto branch = [&](u64 more) {
        effects e = g(more, op & 1 ? r(R::LR) : 0);
        if (!(d & 4)) e.reads.g |= r(R::CTR), e.kills.g |= r(R::CTR), e.writes.g |= r(R::CTR);
        if (!(d & 16)) e.reads.g |= r(R::CR + (a >> 2));
        return e;
    };
    const auto fp_load = [&](u64 reads, u64 kills) { return effects{{reads}, {kills, 1u << d}, {kills, 1u << d}}; };
    const auto fp_store = [&](u64 reads, u64 kills) { return effects{{reads, 1u << d}, {kills}, {kills}}; };
    // VMX's registers, by its own encoding and VMX128's both: more than are read, the one written among them.
    const auto vector = [&](u64 reads) {
        effects e{{reads}, {}, {r(R::CR + 6)}};
        const auto v = [](R &s, u32 n) { s.v[n >> 6] |= u64{1} << (n & 63); };
        const u32 d128 = d | (op >> 2 & 3) << 5, a128 = a | (op >> 5 & 1) << 5 | (op >> 10 & 1) << 6, b128 = b | (op & 3) << 5;
        for (const u32 n : {d, a, b, c, d128, a128, b128, c & 7}) v(e.reads, n);
        for (const u32 n : {d, d128}) v(e.writes, n);
        return e;
    };
    switch (primary) {
        case 2: case 3: return g(r(a), 0);                       // tdi, twi
        case 4: return vector((op & 0x33) == 3 ? a0 | r(b) : 0); // (VMX128's loads and stores)
        case 5: case 6: return vector(0);
        case 7: return g(r(a), r(d));
        case 8: case 12: return g(r(a), r(d) | r(R::CA));
        case 13: return record(g(r(a), r(d) | r(R::CA)), true);
        case 10: case 11: return g(r(a) | r(R::XER), r(R::CR + (d >> 2)));
        case 14: case 15: return g(a0, r(d));
        case 16: return branch(0);
        case 18: return g(0, op & 1 ? r(R::LR) : 0);
        case 19:
            switch ((op >> 1) & 0x3ff) {
                case 0: return g(r(R::CR + (a >> 2)), r(R::CR + (d >> 2)));
                case 16: return branch(r(R::LR));
                case 528: return branch(r(R::CTR));
                case 33: case 129: case 193: case 225: case 257: case 289: case 417: case 449:
                    // (One bit set, the field's others kept.)
                    return g(r(R::CR + (a >> 2)) | r(R::CR + (b >> 2)) | r(R::CR + (d >> 2)), r(R::CR + (d >> 2)));
                case 150: return {}; // isync
                default: return unknown;
            }
        case 20: return rc(r(d) | r(a), r(a));
        case 21: return rc(r(d), r(a));
        case 23: return rc(r(d) | r(b), r(a));
        case 24: case 25: case 26: case 27: return g(r(d), r(a));
        case 28: case 29: return record(g(r(d), r(a)), true);
        case 30: {
            const u32 kind = (op >> 2) & 7;
            return rc(r(d) | (kind == 3 ? r(a) : 0) | (kind >= 4 ? r(b) : 0), r(a));
        }
        case 32: case 34: case 40: case 42: return g(a0, r(d));
        case 33: case 35: case 41: case 43: return g(r(a), r(d) | r(a));
        case 36: case 38: case 44: return g(a0 | r(d), 0);
        case 37: case 39: case 45: return g(r(a) | r(d), r(a));
        case 46: return effects{{a0}, {}, {~u64{0} << d & 0xffffffffu}};
        case 47: return g(a0 | (~u64{0} << d & 0xffffffffu), 0);
        case 48: case 50: return fp_load(a0, 0);
        case 49: case 51: return fp_load(r(a), r(a));
        case 52: case 54: return fp_store(a0, 0);
        case 53: case 55: return fp_store(r(a), r(a));
        case 58: return (op & 3) == 3 ? unknown : (op & 3) == 1 ? g(r(a), r(d) | r(a)) : g(a0, r(d));
        case 62: return (op & 3) > 1 ? unknown : (op & 3) == 1 ? g(r(a) | r(d), r(a)) : g(a0 | r(d), 0);
        case 59: case 63: {
            const u32 xo = (op >> 1) & 0x3ff;
            const u64 cr1 = op & 1 ? r(R::CR + 1) : 0;
            const u32 abc = 1u << a | 1u << b | 1u << c;
            if ((xo & 31) >= 18) return {{0, abc}, {cr1, 1u << d}, {cr1, 1u << d}}; // the arithmetic
            if (primary == 59) return unknown;
            switch (xo) {
                case 0: case 32: return {{0, 1u << a | 1u << b}, {r(R::CR + (d >> 2))}, {r(R::CR + (d >> 2))}};
                case 12: case 14: case 15: case 40: case 72: case 136: case 264: case 814: case 815: case 846:
                    return {{0, 1u << b}, {cr1, 1u << d}, {cr1, 1u << d}};
                case 583: return {{}, {cr1, 1u << d}, {cr1, 1u << d}}; // mffs
                case 711: return {{0, 1u << b}, {cr1}, {cr1}};         // mtfsf
                default: return unknown;
            }
        }
        case 31: break;
        default: return unknown;
    }
    const u32 xo = (op >> 1) & 0x3ff;
    switch (xo & 0x1ff) { // with OE
        case 266: case 40: case 235: case 233: case 75: case 11: case 73: case 9: case 491: case 459: case 489: case 457:
            return arithmetic(r(a) | r(b), r(d));
        case 104: return arithmetic(r(a), r(d));
        case 10: case 8: return arithmetic(r(a) | r(b), r(d) | r(R::CA));
        case 138: case 136: return arithmetic(r(a) | r(b) | r(R::CA), r(d) | r(R::CA));
        case 202: case 200: case 234: case 232: return arithmetic(r(a) | r(R::CA), r(d) | r(R::CA));
        default: break;
    }
    switch (xo) {
        case 0: case 32: return g(r(a) | r(b) | r(R::XER), r(R::CR + (d >> 2)));
        case 4: case 68: return g(r(a) | r(b), 0); // tw, td
        case 23: case 21: case 87: case 279: case 343: case 341: case 534: case 790: case 532: case 20: case 84: return g(a0 | r(b), r(d));
        case 55: case 53: case 119: case 311: case 375: case 373: return g(r(a) | r(b), r(d) | r(a));
        case 151: case 149: case 215: case 407: case 662: case 918: case 660: return g(a0 | r(b) | r(d), 0);
        case 183: case 181: case 247: case 439: return g(r(a) | r(b) | r(d), r(a));
        case 150: case 214: return record(g(a0 | r(b) | r(d), 0), true);
        case 28: case 444: case 316: case 60: case 412: case 124: case 476: case 284: case 24: case 536: case 27: case 539:
            return rc(r(d) | r(b), r(a));
        case 26: case 58: case 954: case 922: case 986: return rc(r(d), r(a));
        case 792: case 794: return rc(r(d) | r(b), r(a) | r(R::CA));
        case 824: case 826: case 827: return rc(r(d), r(a) | r(R::CA));
        case 19: return g(u64{0xff} << R::CR, r(d));
        case 144: {
            u64 fields = 0;
            for (u32 n = 0; n < 8; ++n)
                if (op >> (19 - n) & 1) fields |= r(R::CR + n);
            return g(r(d), fields);
        }
        case 339: case 467: {
            const u32 spr = a | b << 5;
            const u64 which = spr == 8 ? r(R::LR) : spr == 9 ? r(R::CTR) : spr == 1 ? r(R::XER) | r(R::CA) : 0;
            return xo == 339 ? g(which, r(d)) : g(r(d), which);
        }
        case 371: return g(0, r(d));
        case 598: case 854: return {};
        case 54: case 86: case 246: case 278: case 470: case 982: case 1014: return g(a0 | r(b), 0); // the caches'
        case 535: case 599: return fp_load(a0 | r(b), 0);
        case 567: case 631: return fp_load(r(a) | r(b), r(a));
        case 663: case 727: case 983: return fp_store(a0 | r(b), 0);
        case 695: case 759: return fp_store(r(a) | r(b), r(a));
        // VMX's: lvx, lvxl; the element, left and right loads and lvsl, lvsr; the stores.
        case 103: case 359:
        case 6: case 38: case 7: case 39: case 71: case 519: case 551: case 775: case 807:
        case 135: case 167: case 199: case 231: case 487: case 647: case 679: case 903: case 935: {
            effects e{{a0 | r(b)}, {}, {}};
            const bool store = (xo & 0x80) != 0;
            const u64 bit = u64{1} << d;
            if (xo == 103 || xo == 359) e.kills.v[0] = bit;
            else e.reads.v[0] = bit;
            if (!store) e.writes.v[0] = bit;
            return e;
        }
        default: return unknown;
    }
}

// How a block ends.
enum class way : u8 {
    on,          // into the next block: another branch leads there, or a page ends
    jump,        // b
    either,      // a conditional branch (bclr and bcctr too, on where they are not taken)
    call,        // bl, bcl, a call by a register, a system call: back at the next instruction
    returns,     // bclr always
    by_register, // bcctr always
    cut,         // code there that is not in the unit: none to read, never run, past the limits, or an instruction that ends one
};

// As the compiler takes them, in the order to lay out: the start, the likely side after each block, a loop's blocks together.
struct block {
    u64 ea{};
    u32 physical{};
    std::vector<u32> words;
    way end{way::cut};
    // Where it goes on without its branch taken and with it: the address (~0: none known) and the block (-1: out of the unit).
    // After a call `next` is the block it returns to, by a way in.
    u64 next_ea{~u64{0}}, taken_ea{~u64{0}};
    // Of a call folded in: `taken` the function's first block, `next` none; its returns `taken` the block after the call.
    i32 next{-1}, taken{-1};
    u64 by{~u64{0}};    // in a copy of a function's code: the address of the branch it was made for (~0: the unit's own)
    u8 depth{};         // the loops it lies in
    bool head{}, entry{}; // a loop's first block; a way in
    registers live, written; // read before they are written from its start on in the unit; what it may write
    std::vector<u32> loops;  // (their numbers, the outermost first)
};

struct limits {
    u32 instructions{512}, blocks{64};
    u32 looked_at{4096};  // instructions read to choose from
    bool after_calls{};   // on after a call, by a way in at the instruction it returns to
    u32 callee_instructions{}, callee_blocks{6}; // a function folded in: no larger (0 instructions: none is)
};

struct unit {
    std::vector<block> blocks;
    u32 instructions{};
    u32 left_out{}; // blocks that ran and did not fit
};

namespace detail {
struct finder {
    std::vector<block> all;
    std::vector<std::vector<u32>> loops; // each one's blocks

    [[nodiscard]] i32 edge(u32 b, u32 k) const { return k ? all[b].taken : all[b].next; }

    // The loops, by the strongly connected parts: each a loop, its head the block entered from outside it (of several, the one at
    // the lowest address), then again without the ways back to that head. Right for a loop entered at two places too.
    void find_loops(const std::vector<u32> &among) {
        const size_t n = all.size();
        std::vector<u32> index(n), low(n), stack;
        std::vector<bool> in(n), on_stack(n);
        for (u32 b : among) in[b] = true;
        u32 count = 0;
        std::vector<std::vector<u32>> parts;
        std::vector<std::pair<u32, u32>> frames;
        const auto enter = [&](u32 b) { index[b] = low[b] = ++count, stack.push_back(b), on_stack[b] = true, frames.emplace_back(b, 0); };
        for (const u32 root : among) {
            if (index[root]) continue;
            enter(root);
            while (!frames.empty()) {
                const u32 b = frames.back().first;
                if (frames.back().second < 2) {
                    const i32 to = edge(b, frames.back().second++);
                    if (to < 0 || !in[to]) continue;
                    if (!index[to]) enter(static_cast<u32>(to));
                    else if (on_stack[to]) low[b] = std::min(low[b], index[to]);
                    continue;
                }
                frames.pop_back();
                if (!frames.empty()) low[frames.back().first] = std::min(low[frames.back().first], low[b]);
                if (low[b] != index[b]) continue;
                std::vector<u32> part;
                do part.push_back(stack.back()), on_stack[stack.back()] = false, stack.pop_back();
                while (part.back() != b);
                if (part.size() > 1 || edge(b, 0) == static_cast<i32>(b) || edge(b, 1) == static_cast<i32>(b)) parts.push_back(std::move(part));
            }
        }
        for (auto &part : parts) {
            std::vector<bool> here(n), outside(n);
            for (u32 b : part) here[b] = true;
            for (u32 b = 0; b < n; ++b)
                for (u32 k = 0; k < 2 && !here[b]; ++k)
                    if (const i32 to = edge(b, k); to >= 0 && here[to]) outside[to] = true;
            i32 head = -1;
            for (const bool any : {false, true}) {
                if (head >= 0) break;
                for (u32 b : part)
                    if ((any || outside[b] || b == 0) && (head < 0 || all[b].ea < all[head].ea)) head = static_cast<i32>(b);
            }
            const u32 number = static_cast<u32>(loops.size());
            loops.push_back(part);
            all[head].head = true;
            for (u32 b : part) all[b].loops.push_back(number);
            std::erase(part, static_cast<u32>(head));
            if (!part.empty()) find_loops(part);
        }
    }
};
} // namespace detail

// Code gone through from a start.
struct code {
    struct run {
        u64 ea;
        u32 physical, first, count; // `count` of `words` from `first` on; all in one page
    };
    struct place {
        u64 ea, times; // how often it has run
        bool entry;
    };
    u64 start{};
    std::vector<u32> words;
    std::vector<run> runs;     // by address, none over another
    std::vector<place> places; // where blocks begin, by address, the start first (code may not have been found at one)
    // Whether two ways lead to one place, and whether one leads to its own address or below. A unit has ways that meet only with
    // the first, a loop only with both: without what is asked of it, it need not be made.
    bool joined{}, back{};
};
// What a look found, for build(): all a unit is made of, so that it can be made elsewhere and later.
struct found : code {
    struct callee : code {
        bool at_call{}, at_jump{}; // may be folded in where it is called; where it is jumped to
    };
    std::vector<callee> callees;
};

namespace detail {
constexpr u64 NONE = ~u64{0};
struct ending {
    way end;
    u64 next, taken;
};
// Where the instruction at `ea` goes on.
inline ending ends(u32 op, u64 ea) {
    const u32 primary = op >> 26, bo = (op >> 21) & 31, xo = (op >> 1) & 0x3ff;
    const bool always = (bo & 0x14) == 0x14, lk = op & 1, aa = op & 2;
    const auto to = [&](i64 by) { return (aa ? 0 : ea) + static_cast<u64>(by); };
    if (primary == 18) {
        const u64 target = to(static_cast<i32>((op & 0x03fffffc) << 6) >> 6);
        return lk ? ending{way::call, ea + 4, target} : ending{way::jump, NONE, target};
    }
    if (primary == 16) {
        const u64 target = to(static_cast<i16>(op & 0xfffc));
        return lk ? ending{way::call, ea + 4, target} : always ? ending{way::jump, NONE, target} : ending{way::either, ea + 4, target};
    }
    if (primary == 19 && (xo == 16 || xo == 528)) {
        if (lk) return {way::call, ea + 4, NONE};
        if (!always) return {way::either, ea + 4, NONE};
        return {xo == 16 ? way::returns : way::by_register, NONE, NONE};
    }
    if (primary == 17) return {way::call, ea + 4, NONE};
    return {way::on, ea + 4, NONE};
}
// An instruction before which a unit ends: rfid and hrfid, the machine's own call, a word that is none.
inline bool stops(u32 op) {
    const u32 primary = op >> 26, xo = (op >> 1) & 0x3ff;
    return primary <= 1 || (primary == 19 && (xo == 18 || xo == 274));
}
} // namespace detail

namespace detail {
// The code from `f`'s start on. `call(target, bl)`: at a call, whether it is folded in; `jump(target)`: at a jump that leads out.
template<class Read, class Function, class Ran, class Call, class Jump>
void go_through(code &f, u64 start, const limits &most, Read &&read, Function &&function, Ran &&ran, Call &&call, Jump &&jump) {
    f.start = start;
    std::vector<u64> later{start};
    f.places.push_back({start, 0, true});
    // A way to `ea` from the instruction at `from`; whether it stays inside.
    const auto lead = [&](u64 from, u64 ea, bool entry = false) {
        if (ea == NONE || ea < start) return false;
        auto at = std::ranges::lower_bound(f.places, ea, {}, &code::place::ea);
        if (at != f.places.end() && at->ea == ea) f.joined = true;
        else {
            if (function(ea)) return false;
            const u64 times = ran(ea);
            if (!times) return false;
            at = f.places.insert(at, {ea, times, false});
            later.push_back(ea);
        }
        at->entry |= entry, f.back |= ea <= from;
        return true;
    };
    while (!later.empty()) {
        u64 ea = later.back();
        later.pop_back();
        const auto after = std::ranges::upper_bound(f.runs, ea, {}, &code::run::ea);
        if (after != f.runs.begin() && ea - std::prev(after)->ea < 4ull * std::prev(after)->count) {
            f.joined = true; // (gone through already, on the way from above it)
            continue;
        }
        const u64 until = after == f.runs.end() ? NONE : after->ea;
        code::run r{ea, 0, static_cast<u32>(f.words.size()), 0};
        for (;; ea += 4) {
            if (ea == until) {
                f.joined = true;
                break;
            }
            u32 op{}, physical{};
            if (f.words.size() >= most.looked_at || !read(ea, op, physical) || stops(op)) break;
            if (!r.count++) r.physical = physical;
            f.words.push_back(op);
            const ending e = ends(op, ea);
            if (e.end == way::on) {
                if ((ea + 4) & 0xfff) continue;
                lead(ea, ea + 4); // (a page's end)
            } else if (e.end == way::call) {
                if (op >> 26 == 18 && call(e.taken)) lead(ea, e.next);
                else if (most.after_calls) lead(ea, e.next, true);
            } else {
                lead(ea, e.next);
                if (!lead(ea, e.taken) && e.end == way::jump) jump(e.taken);
            }
            break;
        }
        if (r.count) f.runs.insert(after, r);
    }
}
// What a small function may be folded in at: nowhere where a way of it leads on out of what was gone through, or it calls.
inline void judge(found::callee &c, const limits &most) {
    constexpr u64 lr = u64{1} << registers::LR;
    if (c.words.empty() || c.words.size() > most.callee_instructions || c.places.size() > most.callee_blocks) return;
    const auto inside = [&](u64 ea) {
        const auto at = std::ranges::upper_bound(c.runs, ea, {}, &code::run::ea);
        return at != c.runs.begin() && ea - std::prev(at)->ea < 4ull * std::prev(at)->count;
    };
    u32 returns = 0;
    bool leaves_lr = true, by_register = false;
    for (const auto &r : c.runs) {
        const u32 op = c.words[r.first + r.count - 1];
        const ending e = ends(op, r.ea + 4ull * (r.count - 1));
        const bool register_branch = op >> 26 == 19 && e.end != way::on, bclr = register_branch && ((op >> 1) & 0x3ff) == 16;
        if (e.end == way::call || (e.next != NONE && !inside(e.next)) || (e.taken != NONE && !inside(e.taken))) return;
        returns += bclr, by_register |= register_branch && !bclr;
        for (u32 i = 0; i + bclr < r.count; ++i) {
            const effects x = effects_of(c.words[r.first + i]);
            leaves_lr &= !((x.reads.g | x.kills.g | x.writes.g) & lr);
        }
    }
    c.at_jump = true, c.at_call = leaves_lr && !by_register && returns;
    c.joined |= c.at_call && returns > 1; // (more than one way to the block after the call)
}
} // namespace detail

// The code from `start` on. `read(ea, word, physical)`: the instruction there and where it lies in RAM, false where there is none
// to have. `function(ea)`: whether a function is known to start there. `ran(ea)`: how often the block there has run, 0 for one that
// is to be left out (the start's is not asked).
template<class Read, class Function, class Ran>
found look(u64 start, const limits &most, Read &&read, Function &&function, Ran &&ran) {
    found f;
    std::vector<std::pair<u64, i32>> tried; // functions called or jumped to: which of f.callees (-1: not one to fold in)
    const auto fold = [&](u64 target, bool call) {
        if (!most.callee_instructions || target == detail::NONE) return false;
        const auto was = std::ranges::find(tried, target, &std::pair<u64, i32>::first);
        i32 which = -1;
        if (was != tried.end()) which = was->second;
        else {
            if (ran(target)) {
                limits its;
                its.looked_at = most.callee_instructions + 1;
                found::callee c;
                // (All of it, what never ran too: it is small, and nothing of it is to lead out.)
                detail::go_through(c, target, its, read, [](u64) { return false; }, [&](u64 ea) { return std::max<u64>(ran(ea), 1); }, [](u64) { return false; }, [](u64) {});
                detail::judge(c, most);
                if (c.at_call || c.at_jump) which = static_cast<i32>(f.callees.size()), f.callees.push_back(std::move(c));
            }
            tried.emplace_back(target, which);
        }
        if (which < 0 || !(call ? f.callees[which].at_call : f.callees[which].at_jump)) return false;
        f.joined |= f.callees[which].joined, f.back |= f.callees[which].back;
        return true;
    };
    detail::go_through(f, start, most, read, function, ran, [&](u64 target) { return fold(target, true); }, [&](u64 target) { fold(target, false); });
    return f;
}

// The unit of what was found.
inline unit build(const found &from, const limits &most) {
    detail::finder f;
    unit u;
    std::vector<u64> times; // by block
    // The block at an address, of those from `first` on (they stand by address).
    const auto find = [&](u64 ea, size_t first, size_t end) {
        const auto from_here = f.all.begin() + static_cast<std::ptrdiff_t>(first), to_here = f.all.begin() + static_cast<std::ptrdiff_t>(end);
        const auto at = std::ranges::lower_bound(from_here, to_here, ea, {}, &block::ea);
        return at == to_here || at->ea != ea ? -1 : static_cast<i32>(at - f.all.begin());
    };
    // The blocks of code gone through, after those there are, with the ways among them.
    const auto blocks_of = [&](const code &c, bool after_calls) {
        const size_t begin = f.all.size();
        size_t r = 0;
        for (size_t p = 0; p < c.places.size(); ++p) {
            const u64 ea = c.places[p].ea;
            while (r < c.runs.size() && c.runs[r].ea + 4ull * c.runs[r].count <= ea) ++r;
            if (r == c.runs.size() || c.runs[r].ea > ea) {
                if (!p) return;
                continue;
            }
            const code::run &run = c.runs[r];
            const u64 its_end = run.ea + 4ull * run.count, next = p + 1 < c.places.size() ? c.places[p + 1].ea : detail::NONE, end = std::min(its_end, next);
            block b;
            b.ea = ea, b.physical = run.physical + static_cast<u32>(ea - run.ea), b.entry = c.places[p].entry;
            const auto first = c.words.begin() + static_cast<std::ptrdiff_t>(run.first + (ea - run.ea) / 4);
            b.words.assign(first, first + static_cast<std::ptrdiff_t>((end - ea) / 4));
            b.end = way::on, b.next_ea = end;
            if (end == its_end) {
                const detail::ending e = detail::ends(b.words.back(), end - 4);
                if (e.end != way::on) b.end = e.end, b.next_ea = e.next, b.taken_ea = e.end == way::call ? detail::NONE : e.taken;
                else if (r + 1 == c.runs.size() || c.runs[r + 1].ea != end) b.end = way::cut;
            }
            times.push_back(c.places[p].times);
            f.all.push_back(std::move(b));
        }
        const size_t end = f.all.size();
        for (size_t i = begin; i < end; ++i) {
            block &b = f.all[i];
            b.next = b.end == way::cut || (b.end == way::call && !after_calls) ? -1 : find(b.next_ea, begin, end), b.taken = find(b.taken_ea, begin, end);
        }
    };
    blocks_of(from, most.after_calls);
    const u32 own = static_cast<u32>(f.all.size());
    if (!own) return u;
    // The functions folded in, each block's its own copy.
    std::vector<std::pair<u32, u32>> copies(from.callees.empty() ? 0 : own); // by block: those from the first to before the second
    for (u32 b = 0; b < copies.size(); ++b) {
        const bool call = f.all[b].end == way::call;
        if (!(call && f.all[b].words.back() >> 26 == 18) && !(f.all[b].end == way::jump && f.all[b].taken < 0)) continue;
        const u64 at = f.all[b].ea + 4ull * (f.all[b].words.size() - 1), target = detail::ends(f.all[b].words.back(), at).taken;
        const auto c = std::ranges::find(from.callees, target, &code::start);
        if (c == from.callees.end() || !(call ? c->at_call : c->at_jump)) continue;
        const u32 first = static_cast<u32>(f.all.size());
        blocks_of(*c, false);
        copies[b] = {first, static_cast<u32>(f.all.size())};
        const i32 after = call ? find(at + 4, 0, own) : -1;
        for (u32 i = first; i < f.all.size(); ++i) {
            block &x = f.all[i];
            x.entry = false, x.by = at;
            if (call && x.words.back() >> 26 == 19 && (x.end == way::returns || x.end == way::either)) x.taken_ea = at + 4, x.taken = after;
        }
        f.all[b].taken_ea = target, f.all[b].taken = static_cast<i32>(first);
        if (call) f.all[b].next = -1;
    }
    std::vector<u32> every(f.all.size());
    for (u32 i = 0; i < every.size(); ++i) every[i] = i;
    f.find_loops(every);

    // Which of them, where they do not all fit: from the start on, a loop whole where it is come to, or of one too large its inner
    // ones whole. The most often run first.
    std::vector<bool> in(f.all.size()), refused(f.all.size());
    u32 blocks = 0, instructions = 0;
    // The ways out of what is taken: the most often run on top, of two alike the first block's, its next before its taken.
    struct edge_out {
        u64 times;
        u32 way;
        i32 to;
        bool operator<(const edge_out &o) const { return times != o.times ? times < o.times : way > o.way; }
    };
    std::priority_queue<edge_out> out;
    const auto ways_of = [&](u32 b) {
        for (u32 k = 0; k < 2; ++k)
            if (const i32 to = f.edge(b, k); to >= 0 && !in[to]) out.push({times[to], 2 * b + k, to});
    };
    std::vector<u32> with; // (a block's copies come and stay with it)
    const auto fits = [&](const std::vector<u32> &asked) {
        with.clear();
        for (const u32 b : asked) {
            if (b >= own) continue;
            with.push_back(b);
            if (!copies.empty())
                for (u32 i = copies[b].first; i < copies[b].second; ++i) with.push_back(i);
        }
        const auto &these = copies.empty() ? asked : with;
        u32 more = 0, words = 0;
        for (u32 b : these)
            if (!in[b]) ++more, words += static_cast<u32>(f.all[b].words.size());
        if (blocks + more > most.blocks || instructions + words > most.instructions) return false;
        for (u32 b : these)
            if (!in[b]) in[b] = true, ways_of(b);
        blocks += more, instructions += words;
        return true;
    };
    const auto take = [&](u32 b) {
        for (const u32 loop : f.all[b].loops)
            if (fits(f.loops[loop])) return true;
        if (fits({b})) return true;
        if (copies.empty() || copies[b].first == copies[b].second) return false;
        // Without the function it calls or jumps to.
        block &x = f.all[b];
        copies[b] = {}, x.taken = -1, ++u.left_out;
        if (x.end == way::call) {
            x.taken_ea = detail::NONE;
            if (most.after_calls)
                if (x.next = find(x.next_ea, 0, own); x.next >= 0) f.all[x.next].entry = true;
        }
        return fits({b});
    };
    if (!take(0)) { // (a first block longer than a unit may be: its beginning)
        block &b = f.all[0];
        b.words.resize(most.instructions), b.end = way::cut, b.next = b.taken = -1;
        b.next_ea = from.start + 4ull * most.instructions, b.taken_ea = detail::NONE;
        in[0] = true, instructions = most.instructions, blocks = 1, ++u.left_out;
    }
    while (!out.empty()) {
        const u32 best = static_cast<u32>(out.top().to);
        out.pop();
        if (!in[best] && !refused[best] && !take(best)) refused[best] = true, ++u.left_out;
    }

    // The order: after each block the side more often run (of two alike the next one), staying in a loop until it is all laid.
    std::vector<i32> place(f.all.size(), -1);
    std::vector<u32> order;
    const auto left_in = [&](u32 loop) {
        i32 first = -1;
        for (u32 b : f.loops[loop])
            if (in[b] && place[b] < 0 && (first < 0 || f.all[b].ea < f.all[first].ea)) first = static_cast<i32>(b);
        return first;
    };
    for (i32 at = 0; at >= 0;) {
        place[at] = static_cast<i32>(order.size()), order.push_back(static_cast<u32>(at));
        const block &b = f.all[at];
        i32 fallback = -1;
        u32 stay = ~0u;
        for (size_t k = b.loops.size(); k-- > 0 && fallback < 0;) stay = b.loops[k], fallback = left_in(stay);
        i32 next = -1;
        u64 next_ran = 0;
        for (u32 k = 0; k < 2; ++k) {
            const i32 to = f.edge(static_cast<u32>(at), k);
            if (to < 0 || !in[to] || place[to] >= 0) continue;
            if (fallback >= 0 && std::ranges::find(f.all[to].loops, stay) == f.all[to].loops.end()) continue;
            if (next < 0 || times[to] > next_ran) next = to, next_ran = times[to];
        }
        if (next < 0) next = fallback;
        for (u32 x = 0; x < f.all.size() && next < 0; ++x)
            if (in[x] && place[x] < 0) next = static_cast<i32>(x);
        at = next;
    }
    for (const u32 b : order) u.blocks.push_back(std::move(f.all[b]));
    for (block &b : u.blocks) {
        b.next = b.next < 0 ? -1 : place[b.next], b.taken = b.taken < 0 ? -1 : place[b.taken];
        b.depth = static_cast<u8>(std::min<size_t>(b.loops.size(), 255));
    }
    u.instructions = instructions;

    // Live over the unit's own ways alone: at a call and a way out all is in memory.
    std::vector<registers> writes(u.blocks.size());
    for (size_t i = 0; i < u.blocks.size(); ++i)
        for (block &b = u.blocks[i]; const u32 op : b.words) {
            const effects x = effects_of(op);
            b.live |= x.reads.without(b.written), b.written |= x.kills, writes[i] |= x.writes; // (`written` the kills for now)
        }
    for (bool more = true; more;) {
        more = false;
        for (size_t i = u.blocks.size(); i-- > 0;) {
            block &b = u.blocks[i];
            registers live = b.live;
            if (b.end != way::call && b.next >= 0) live |= u.blocks[b.next].live.without(b.written);
            if (b.taken >= 0) live |= u.blocks[b.taken].live.without(b.written);
            if (!(live == b.live)) b.live = live, more = true;
        }
    }
    for (size_t i = 0; i < u.blocks.size(); ++i) u.blocks[i].written = writes[i];
    return u;
}
// Both at once.
template<class Read, class Function, class Ran>
unit build(u64 start, const limits &most, Read &&read, Function &&function, Ran &&ran) {
    return build(look(start, most, read, function, ran), most);
}

// As a trace with its flow: one segment a block, in their order. What only the machine knows of a word (trace_segment::io and
// specs), the mappings and the pages are the engine's to add.
inline trace as_trace(const unit &u) {
    constexpr u64 cr = u64{0xff} << registers::CR;
    trace t;
    for (const block &b : u.blocks) {
        trace_segment s;
        s.ea = b.ea, s.physical = b.physical, s.words = b.words;
        t.segments.push_back(std::move(s));
        block_flow f;
        f.taken = b.taken, f.next = b.next, f.depth = b.depth, f.head = b.head, f.entry = b.entry;
        f.live = b.live.g & ~cr, f.written = b.written.g & ~cr;
        f.live_cr = static_cast<u8>(b.live.g >> registers::CR), f.written_cr = static_cast<u8>(b.written.g >> registers::CR);
        f.live_fpr = b.live.f, f.written_fpr = b.written.f;
        f.live_vr = {b.live.v[0], b.live.v[1]}, f.written_vr = {b.written.v[0], b.written.v[1]};
        t.flow.push_back(f);
    }
    return t;
}

} // namespace PPC::jit::region
#endif
