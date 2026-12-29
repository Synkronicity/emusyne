// The finder of a function's blocks (jit/ppc_region.h).
//
// usage: ppc-region-tests [--seed N] [--rounds N]
//
// What it says an instruction reads and writes, against the interpreter: each instruction it knows runs on random registers, then
// again with every register it is said not to read changed. All it writes must come out the same, what it is said to write whole
// too, and no register may change that it is not said to write. Then units of random code: their ways, limits, order and loops, and
// what is live by random walks through them. Exit status 1 where anything is wrong.
#include <bit>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <random>
#include <set>
#include <string>
#include <vector>

#include "component/cpu/ppc/jit/ppc_region.h"
#include "component/cpu/ppc/ppc.h"

namespace {
using namespace PPC::jit::region;
u64 checks{}, failures{};
u64 ways_added{}; // ways in that the look did not say
bool check(bool ok, const char *what, const std::string &at = {}) {
    ++checks;
    if (!ok && failures++ < 40) std::fprintf(stderr, "%s%s%s\n", what, at.empty() ? "" : ": ", at.c_str());
    return ok;
}
#define CHECK(x) check(x, #x)

std::mt19937_64 rng{1};

struct stored {
    u64 ea, value;
    u32 size;
    bool operator==(const stored &) const = default;
};
// Memory whose bytes are made of their addresses; what is stored is noted, not kept.
struct memory {
    u32 op{};
    std::vector<stored> writes;
    static u64 read(void *, u64 ea, u32 size) {
        u64 v = 0;
        for (u32 i = 0; i < size; ++i) v = v << 8 | ((static_cast<u32>(ea) + i) * 0x9e3779b1u >> 24);
        return v;
    }
    static void write(void *ctx, u64 ea, u32 size, u64 value) { static_cast<memory *>(ctx)->writes.push_back({ea, size == 8 ? value : value & ((u64{1} << (8 * size)) - 1), size}); }
    static u32 fetch(void *ctx, u64) { return static_cast<memory *>(ctx)->op; }
};

constexpr u32 CA_BIT = 1u << 29;
constexpr u64 AT = 0x80001000u;
u64 key(const PPC::regs_t &r, u32 k) {
    if (k < 32) return r.gpr[k];
    if (k < 40) return r.crf[k - 32];
    return k == registers::LR ? r.lr : k == registers::CTR ? r.ctr : k == registers::CA ? (r.xer & CA_BIT) != 0 : r.xer & ~CA_BIT;
}
void set_key(PPC::regs_t &r, u32 k, u64 v) {
    if (k < 32) r.gpr[k] = v;
    else if (k < 40) r.crf[k - 32] = v & 0xf;
    else if (k == registers::LR) r.lr = v;
    else if (k == registers::CTR) r.ctr = v;
    else if (k == registers::CA) r.xer = (r.xer & ~CA_BIT) | (v & 1 ? CA_BIT : 0);
    else r.xer = (r.xer & CA_BIT) | (static_cast<u32>(v) & 0xc000007fu);
}
// Numbers that make something happen: small ones, all ones, signs, floats and any.
u64 some_value() {
    switch (rng() % 8) {
        case 0: return rng() % 64;
        case 1: return ~u64{0};
        case 2: return u64{1} << (rng() % 64);
        case 3: return static_cast<u64>(static_cast<i64>(static_cast<i32>(rng())));
        case 4: return std::bit_cast<u64>(static_cast<double>(static_cast<i32>(rng())) / 256.0);
        default: return rng();
    }
}
void randomize(PPC::regs_t &r, const registers &which) {
    for (u32 k = 0; k < registers::KEYS; ++k)
        if (which.g >> k & 1) set_key(r, k, some_value());
    for (u32 k = 0; k < 32; ++k)
        if (which.f >> k & 1) r.fpr[k] = some_value();
    for (u32 k = 0; k < 128; ++k)
        if (which.v[k >> 6] >> (k & 63) & 1)
            for (u32 &w : r.vr[k].w) w = static_cast<u32>(some_value());
}
bool same(const PPC::regs_t &x, const PPC::regs_t &y, u32 kind, u32 n) {
    return kind == 0 ? key(x, n) == key(y, n) : kind == 1 ? x.fpr[n] == y.fpr[n] : !std::memcmp(x.vr[n].w, y.vr[n].w, 16);
}
bool has(const registers &s, u32 kind, u32 n) { return kind == 0 ? s.g >> n & 1 : kind == 1 ? s.f >> n & 1 : s.v[n >> 6] >> (n & 63) & 1; }

struct bench {
    std::unique_ptr<PPC::core> cpu = std::make_unique<PPC::core>();
    memory mem;
    bench() {
        cpu->reset();
        cpu->mem = {&mem, memory::read, memory::write, memory::fetch};
    }
    // One instruction from these registers: false where it did not simply run on (an interrupt, a stop).
    bool run(PPC::regs_t &r, u32 op) {
        mem.op = op, mem.writes.clear();
        cpu->regs = r;
        cpu->regs.pc = AT;
        cpu->stopped = false;
        cpu->run(1);
        r = cpu->regs;
        if (cpu->stopped) return false;
        const u64 pc = r.pc;
        return !(pc < 0x3000 && (pc & 0xff) == 0); // (a vector)
    }
};

void effects_against_interpreter(u32 rounds) {
    bench b;
    const registers all = registers::all();
    std::map<std::string, u64> held, unknown;
    static const u32 primaries[] = {2, 3, 4, 5, 6, 7, 8, 10, 11, 12, 13, 14, 15, 16, 18, 19, 20, 21, 23, 24, 25, 26, 27, 28, 29, 30, 31, 31, 31, 31, 31, 31, 32, 33, 34, 35,
                                    36, 37, 38, 39, 40, 41, 42, 43, 44, 45, 46, 47, 48, 49, 50, 51, 52, 53, 54, 55, 58, 59, 59, 62, 63, 63, 4, 4, 5, 6};
    for (u32 i = 0; i < rounds; ++i) {
        const u32 op = primaries[rng() % std::size(primaries)] << 26 | (static_cast<u32>(rng()) & 0x03ffffff);
        const PPC::op_entry *e = PPC::decode(op);
        if (!e) continue;
        const effects x = effects_of(op);
        if (x.reads == all && x.writes == all) {
            ++unknown[e->name];
            continue;
        }
        char text[96];
        PPC::disassemble(op, AT, text, sizeof text);
        const auto told = [&](const char *what, u32 kind, u32 n) {
            char line[200];
            std::snprintf(line, sizeof line, "%08x %s: %s %s%u", op, text, what, kind == 0 ? "key " : kind == 1 ? "f" : "v", n);
            return std::string(line);
        };
        PPC::regs_t from{};
        randomize(from, all);
        from.msr = b.cpu->regs.msr;
        from.msr &= ~PPC::MSR_SF;
        from.msr |= PPC::MSR_FP | PPC::MSR_VEC;
        if (rng() & 1) from.msr |= PPC::MSR_SF;
        PPC::regs_t other = from;
        randomize(other, all.without(x.reads));
        const PPC::regs_t was = from, other_was = other;
        if (!b.run(from, op)) continue;
        const std::vector<stored> stores = b.mem.writes;
        if (!check(b.run(other, op), "stops with other registers unread", text)) continue;
        ++held[e->name];
        check(stores == b.mem.writes, "stores something else with other registers it is not said to read", text);
        check(from.pc == other.pc, "goes elsewhere with other registers it is not said to read", text);
        for (u32 kind = 0; kind < 3; ++kind)
            for (u32 n = 0; n < (kind == 0 ? registers::KEYS : kind == 1 ? 32u : 128u); ++n) {
                const bool may = has(x.writes, kind, n), whole = has(x.kills, kind, n);
                if (whole && !may) check(false, "whole and not said to be written", told("", kind, n));
                if (!may && !same(from, was, kind, n)) check(false, "changed and not said to be", told("changes", kind, n));
                if (whole && !same(from, other, kind, n)) check(false, "not the same with other registers", told("differs in", kind, n));
                if (!whole && !same(from, other, kind, n) && !same(other, other_was, kind, n)) check(false, "neither left nor written the same", told("differs in", kind, n));
                checks += 3;
            }
    }
    u64 total = 0;
    for (const auto &[name, n] : held) total += n;
    std::printf("instructions: %zu kinds held against the interpreter in %llu runs; %zu kinds said to read and write everything:", held.size(), static_cast<unsigned long long>(total), unknown.size());
    for (const auto &[name, n] : unknown) std::printf(" %s", name.c_str());
    std::printf("\n");
}

// ---- Units ----
constexpr u32 BLR = 0x4e800020, BCTR = 0x4e800420, NOP = 0x60000000;
u32 b(i64 by, bool lk = false) { return 18u << 26 | (static_cast<u32>(by) & 0x03fffffc) | lk; }
u32 bne(i64 by) { return 0x40820000u | (static_cast<u32>(by) & 0xfffc); }
u32 addi(u32 d, u32 a, u32 n) { return 14u << 26 | d << 21 | a << 16 | n; }

u64 looking = 0, making = 0, useless = 0; // nanoseconds; looks that said already that there is nothing to make
unit find(const std::vector<u32> &code, limits most = {}, const std::set<u64> &functions = {}, const std::map<u64, u64> &runs = {}, u64 start = AT) {
    const auto now = [] { return static_cast<u64>(std::chrono::steady_clock::now().time_since_epoch() / std::chrono::nanoseconds(1)); };
    const u64 t0 = now();
    const found f = look(start, most, [&](u64 ea, u32 &op, u32 &physical) {
        if (ea < AT || ea - AT >= 4 * code.size()) return false;
        op = code[(ea - AT) / 4], physical = static_cast<u32>(ea & 0x1fffffff);
        return true;
    }, [&](u64 ea) { return functions.contains(ea); }, [&](u64 ea) { return runs.contains(ea) ? runs.at(ea) : u64{1}; });
    const u64 t1 = now();
    unit u = build(f, most);
    looking += t1 - t0, making += now() - t1;
    // What the engine goes by before the unit is made (ci::engine::enqueue: the mappings of a region's own first page): a way in is
    // always at a place the look told, one that build() adds behind a call without room for its callee too.
    for (const block &x : u.blocks) {
        const auto at = std::ranges::find(f.places, x.ea, &found::place::ea);
        if (!x.entry || x.by != ~u64{0}) continue;
        CHECK(at != f.places.end());
        ways_added += at != f.places.end() && !at->entry;
    }
    // What a look says of all units there.
    bool meets = false, loop = false;
    std::vector<u32> ways(u.blocks.size());
    for (const block &x : u.blocks) {
        loop |= x.head;
        for (const i32 to : {x.next, x.taken})
            if (to >= 0) meets |= ++ways[static_cast<size_t>(to)] > 1;
    }
    CHECK(f.joined || (!meets && !loop));
    CHECK(f.back || !loop);
    useless += !f.joined;
    return u;
}
i32 at(const unit &u, u32 index) {
    for (u32 i = 0; i < u.blocks.size(); ++i)
        if (u.blocks[i].ea == AT + 4 * index) return static_cast<i32>(i);
    return -1;
}

u64 calls_in = 0, jumps_in = 0, returns_in = 0;
// A function's copy: entered by the one branch it was made for, left by its returns alone, to behind the call.
void folded(const unit &u, const block &x, const limits &most) {
    const u64 none = ~u64{0}, last = x.ea + 4 * x.words.size() - 4;
    const u32 op = x.words.back();
    const bool bclr = op >> 26 == 19 && ((op >> 1) & 0x3ff) == 16;
    const auto to = [&](i32 k) -> const block & { return u.blocks[static_cast<size_t>(k)]; };
    if (!most.callee_instructions) CHECK(x.by == none);
    if (x.end == way::call) {
        CHECK(x.by == none);
        if (x.taken < 0) CHECK(x.next == -1 || (most.after_calls && to(x.next).entry));
        else {
            CHECK(x.next == -1 && op >> 26 == 18 && (op & 1) && to(x.taken).by == last && to(x.taken).ea == PPC::jit::region::detail::ends(op, last).taken);
            ++calls_in;
        }
        return;
    }
    if (x.next >= 0) CHECK(to(x.next).by == x.by);
    if (x.taken >= 0 && to(x.taken).by != x.by) {
        if (x.by == none) CHECK(x.end == way::jump && to(x.taken).by == last), ++jumps_in;
        else CHECK(bclr && to(x.taken).by == none && to(x.taken).ea == x.by + 4), ++returns_in;
    }
    if (x.by == none) return;
    const block *from = nullptr;
    u32 instructions = 0, count = 0;
    for (const block &b : u.blocks) {
        if (b.ea + 4 * b.words.size() - 4 == x.by && b.by == none) from = &b;
        if (b.by == x.by) ++count, instructions += static_cast<u32>(b.words.size());
    }
    CHECK(from && instructions <= most.callee_instructions && count <= most.callee_blocks && !x.entry && x.end != way::cut);
    if (!from) return;
    CHECK(from->end == way::call || from->end == way::jump);
    if (!bclr) CHECK((x.end == way::jump || x.end == way::by_register || x.next >= 0) && ((x.end != way::jump && x.end != way::either) || x.taken >= 0 || op >> 26 == 19));
    if (from->end != way::call) return;
    // (After the call where that is in the unit, else out of it.)
    if (bclr) {
        bool there = false;
        for (const block &b : u.blocks) there |= b.by == none && b.ea == x.by + 4;
        CHECK(x.taken_ea == x.by + 4 && there == (x.taken >= 0));
    }
    CHECK(x.end != way::by_register);
    for (size_t i = 0; i + bclr < x.words.size(); ++i) {
        const effects e = effects_of(x.words[i]);
        CHECK(!((e.reads.g | e.kills.g | e.writes.g) >> registers::LR & 1));
    }
}

void whole(const unit &u, const limits &most) {
    u32 words = 0;
    std::set<std::pair<u64, u64>> places;
    CHECK(!u.blocks.empty() && u.blocks[0].entry && u.blocks[0].ea == AT);
    CHECK(u.blocks.size() <= most.blocks);
    for (u32 i = 0; i < u.blocks.size(); ++i) {
        const block &x = u.blocks[i];
        words += static_cast<u32>(x.words.size());
        CHECK(!x.words.empty());
        CHECK((x.ea >> 12) == ((x.ea + 4 * x.words.size() - 4) >> 12));
        for (u32 k = 0; k < x.words.size(); ++k) CHECK(places.insert({x.by, x.ea + 4 * k}).second);
        const i32 count = static_cast<i32>(u.blocks.size());
        CHECK(x.next >= -1 && x.next < count && x.taken >= -1 && x.taken < count);
        if (x.next >= 0) CHECK(u.blocks[x.next].ea == x.next_ea);
        if (x.taken >= 0) CHECK(u.blocks[x.taken].ea == x.taken_ea);
        folded(u, x, most);
        CHECK(x.depth == x.loops.size());
        if (!most.after_calls) CHECK(x.entry == (i == 0));
    }
    CHECK(words == u.instructions && words <= most.instructions);
    std::map<u32, std::vector<u32>> loops;
    for (u32 i = 0; i < u.blocks.size(); ++i)
        for (const u32 l : u.blocks[i].loops) loops[l].push_back(i);
    // (A loop's blocks one after the other.)
    if (!u.left_out)
        for (const auto &[l, these] : loops) CHECK(these.back() - these.front() + 1 == these.size());
    const PPC::jit::trace made = as_trace(u);
    CHECK(made.segments.size() == u.blocks.size() && made.flow.size() == u.blocks.size());
    for (u32 i = 0; i < u.blocks.size(); ++i) {
        const auto &f = made.flow[i];
        CHECK(made.segments[i].ea == u.blocks[i].ea && made.segments[i].words == u.blocks[i].words && f.next == u.blocks[i].next && f.taken == u.blocks[i].taken);
        CHECK((f.live | u64{f.live_cr} << registers::CR) == u.blocks[i].live.g && (f.written | u64{f.written_cr} << registers::CR) == u.blocks[i].written.g);
    }
}

// Every register a walk reads before it writes it is live where the walk began.
void walks(const unit &u) {
    for (u32 w = 0; w < 24; ++w) {
        const u32 from = static_cast<u32>(rng() % u.blocks.size());
        registers written, read;
        i32 at = static_cast<i32>(from);
        for (u32 steps = 0; steps < 40 && at >= 0; ++steps) {
            const block &x = u.blocks[at];
            for (const u32 op : x.words) {
                const effects e = effects_of(op);
                read |= e.reads.without(written), written |= e.kills;
            }
            at = x.end == way::call && x.taken < 0 ? -1 : x.taken >= 0 && (x.next < 0 || rng() & 1) ? x.taken : x.next;
        }
        CHECK(read.without(u.blocks[from].live) == registers{});
    }
}

void units(u32 rounds) {
    // if and else, then a loop with a loop in it: r3 counted, r4 read after both.
    const std::vector<u32> code{
        addi(3, 0, 1), bne(12),                      // 0: to 4
        addi(4, 0, 2), b(8),                         // 2: to 5
        addi(4, 0, 3),                               // 4
        addi(5, 5, 1),                               // 5: the outer loop's head
        addi(6, 6, 1), bne(-4),                      // 6: the inner loop
        addi(7, 4, 0), bne(-16),                     // 8: to 5
        b(0x100, true),                              // 10: a call
        addi(8, 3, 0), BLR,                          // 11
    };
    {
        const unit u = find(code);
        whole(u, {}), walks(u);
        CHECK(at(u, 2) >= 0 && at(u, 4) >= 0 && at(u, 5) >= 0 && at(u, 6) >= 0 && at(u, 10) >= 0 && at(u, 11) < 0);
        const block &outer = u.blocks[at(u, 5)], &inner = u.blocks[at(u, 6)], &last = u.blocks[at(u, 8)];
        CHECK(outer.head && outer.depth == 1 && inner.head && inner.depth == 2 && !last.head && last.depth == 1);
        CHECK(outer.live.g >> 4 & 1 && !(u.blocks[0].live.g >> 4 & 1) && !(outer.live.g >> 7 & 1));
        CHECK(u.blocks[at(u, 0)].written.g >> 3 & 1);
    }
    {
        limits most;
        most.after_calls = true;
        const unit u = find(code, most);
        whole(u, most);
        CHECK(at(u, 11) >= 0 && u.blocks[at(u, 11)].entry && u.blocks[at(u, 10)].next == at(u, 11));
    }
    {
        limits most;
        most.callee_instructions = 24;
        // A loop with two calls of one function (r3 up, back where cr0 says so, else r4 up too), then a jump to one that restores LR.
        const std::vector<u32> calls{
            b(28, true), addi(5, 5, 1), b(20, true), bne(-12), // 0
            b(28), NOP, NOP,                                   // 4: to 11
            addi(3, 3, 1), 0x4c820020u, addi(4, 4, 1), BLR,    // 7: the function (bnelr)
            0x7d8803a6u, BLR,                                  // 11: mtlr r12
        };
        const std::set<u64> functions{AT + 28, AT + 44};
        const unit u = find(calls, most, functions);
        whole(u, most), walks(u);
        u32 first = 0, second = 0, restores = 0, entries = 0;
        for (const block &x : u.blocks) first += x.by == AT, second += x.by == AT + 8, restores += x.by == AT + 16, entries += x.entry;
        CHECK(first == 2 && second == 2 && restores == 1 && entries == 1);
        CHECK(u.blocks[0].head && u.blocks[0].taken >= 0 && u.blocks[u.blocks[0].taken].depth == 1);
        CHECK(find(calls, {}, functions).blocks.size() == 1);
        // LR written in it, or a call: not at a call.
        CHECK(find({b(12, true), NOP, BLR, 0x7d8803a6u, BLR}, most).blocks.size() == 1);
        CHECK(find({b(12, true), NOP, BLR, b(-8, true), BLR}, most).blocks.size() == 1);
        // Too large with the function, not without: the call as ever.
        most.instructions = 12, most.after_calls = true;
        std::vector<u32> large(30, NOP);
        large[0] = b(40, true), large[9] = BLR, large[29] = BLR;
        const unit w = find(large, most);
        whole(w, most);
        CHECK(w.blocks.size() == 2 && w.left_out == 1 && w.blocks[0].next == 1 && w.blocks[1].entry);
    }
    CHECK(at(find(code, {}, {}, {{AT + 16, 0}}), 4) < 0);                           // never run: left out
    CHECK(find({b(8), NOP, NOP, BLR}, {}, {AT + 8}).blocks.size() == 1);            // a jump to a function: a way out
    CHECK(find({NOP, b(-4), BLR}, {}, {}, {}, AT + 4).blocks.size() == 1);          // to below the start: a way out
    CHECK(find({0, BLR}).blocks.empty());                                          // no code there
    {
        limits small;
        small.instructions = 4; // the outer loop does not fit after the start, the inner does
        const unit u = find({bne(8), BLR, addi(5, 5, 1), addi(6, 6, 1), bne(-4), addi(7, 7, 1), addi(7, 7, 1), bne(-20), BLR}, small);
        CHECK(u.instructions <= 4 && u.left_out);
    }
    {
        std::vector<u32> long_one(1023, NOP);
        long_one[1023 - 1] = BLR;
        limits most;
        whole(find(long_one, most), most); // cut at the limit
        limits larger;
        larger.instructions = 4000;
        const unit u = find(std::vector<u32>(1500, NOP), larger); // a page's end in it
        whole(u, larger);
        CHECK(u.blocks.size() == 2 && u.blocks[0].words.size() == 1024 && u.blocks[0].end == way::on && u.blocks[1].end == way::cut);
    }
    // Random code: branches anywhere among instructions of every kind.
    u64 blocks = 0, in_loops = 0, cut = 0;
    for (u32 i = 0; i < rounds; ++i) {
        std::vector<u32> random(4 + rng() % 300);
        for (u32 n = 0; n < random.size(); ++n) {
            const i64 by = 4 * (static_cast<i64>(rng() % random.size()) - static_cast<i64>(n));
            switch (rng() % 16) {
                case 0: case 1: random[n] = bne(by); break;
                case 2: random[n] = rng() & 1 ? b(by) : b(by, true); break;
                case 3: random[n] = rng() % 3 ? NOP : rng() & 1 ? BLR : BCTR; break;
                case 4: random[n] = 31u << 26 | (static_cast<u32>(rng()) & 0x03ffffff); break;
                default: random[n] = addi(rng() % 32, rng() % 32, rng() % 100);
            }
        }
        limits most;
        most.after_calls = rng() & 1;
        if (rng() & 1) most.instructions = 1 + rng() % 200, most.blocks = 1 + rng() % 40;
        std::set<u64> functions;
        // (Of half of them small functions, called and jumped to.)
        if (i % 4 >= 2) {
            most.callee_instructions = 4 + rng() % 24, most.callee_blocks = 1 + rng() % 7;
            const u32 body = static_cast<u32>(random.size());
            std::vector<u32> starts;
            for (u32 n = 1 + rng() % 6; n; --n) {
                starts.push_back(static_cast<u32>(random.size()));
                const u32 size = 1 + rng() % 20;
                for (u32 k = 0; k + 1 < size; ++k)
                    random.push_back(rng() % 6 == 0 ? bne(4 * (static_cast<i64>(rng() % size) - static_cast<i64>(k))) : rng() % 12 == 0 ? 0x4c820020u : rng() % 60 == 0 ? 0x7d8803a6u : addi(rng() % 32, rng() % 32, rng() % 100));
                random.push_back(rng() % 10 ? BLR : BCTR);
            }
            for (const u32 x : starts) functions.insert(AT + 4 * x);
            for (u32 n = 0; n < body; ++n)
                if (rng() % 12 == 0) random[n] = b(4 * (static_cast<i64>(starts[rng() % starts.size()]) - static_cast<i64>(n)), rng() % 4 != 0);
        }
        std::map<u64, u64> runs;
        for (u32 n = 0; n < random.size() && i & 1; ++n) {
            if (rng() % 64 == 0) functions.insert(AT + 4 * n);
            if (rng() % 4 == 0) runs[AT + 4 * n] = rng() % 5;
        }
        const unit u = find(random, most, functions, runs);
        if (u.blocks.empty()) continue; // (nothing at the start)
        whole(u, most), walks(u);
        blocks += u.blocks.size(), cut += u.left_out != 0;
        for (const block &x : u.blocks) in_loops += x.depth != 0;
    }
    std::printf("units: %u of random code, %llu blocks, %llu in loops, %llu units cut by their limits\n", rounds, static_cast<unsigned long long>(blocks),
                static_cast<unsigned long long>(in_loops), static_cast<unsigned long long>(cut));
    std::printf("folded in: %llu calls, %llu jumps, %llu returns to behind the call\n", static_cast<unsigned long long>(calls_in), static_cast<unsigned long long>(jumps_in), static_cast<unsigned long long>(returns_in));
    CHECK(ways_added > 0); // (else the case above was never met)
    std::printf("ways in made for a call without room for its callee: %llu\n", static_cast<unsigned long long>(ways_added));
    std::printf("a unit: %.2f us to look, %.2f us to make; %llu looks found nothing to make\n", static_cast<double>(looking) / 1e3 / rounds,
                static_cast<double>(making) / 1e3 / rounds, static_cast<unsigned long long>(useless));
}
} // namespace

int main(int argc, char **argv) {
    u32 rounds = 200'000;
    for (int i = 1; i + 1 < argc; i += 2) {
        if (!std::strcmp(argv[i], "--seed")) rng.seed(std::strtoull(argv[i + 1], nullptr, 0));
        else if (!std::strcmp(argv[i], "--rounds")) rounds = static_cast<u32>(std::strtoul(argv[i + 1], nullptr, 0));
    }
    effects_against_interpreter(rounds);
    units(rounds / 20);
    std::printf("%llu checks, %llu wrong\n", static_cast<unsigned long long>(checks), static_cast<unsigned long long>(failures));
    return failures ? 1 : 0;
}
