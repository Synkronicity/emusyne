// The Xbox 360's waiting loops (system/xbox360/xbox360_wait_loop.h): which loops a thread can only wait in, found by running a
// round on a copy of its registers. Code written here word by word, in RAM of its own: addresses below 64 KB are that RAM, the
// page at 0x8000 a device's.
#include <cstdio>
#include <initializer_list>
#include <vector>

#include "system/xbox360/xbox360_wait_loop.h"

namespace {
using XBOX360::wait_loop;
int failures = 0;
void check(const char *what, bool got, bool want) {
    if (got == want) return;
    ++failures;
    std::printf("FAIL %s: %s, expected %s\n", what, got ? "waits" : "does not wait", want ? "waits" : "does not");
}
void expect(const char *what, bool ok) {
    if (ok) return;
    ++failures;
    std::printf("FAIL %s\n", what);
}

constexpr u32 d_form(u32 op, u32 rt, u32 ra, i32 d) { return op << 26 | rt << 21 | ra << 16 | (static_cast<u32>(d) & 0xffff); }
constexpr u32 addi(u32 rt, u32 ra, i32 v) { return d_form(14, rt, ra, v); }
constexpr u32 lwz(u32 rt, u32 ra, i32 d) { return d_form(32, rt, ra, d); }
constexpr u32 stw(u32 rs, u32 ra, i32 d) { return d_form(36, rs, ra, d); }
constexpr u32 stwu(u32 rs, u32 ra, i32 d) { return d_form(37, rs, ra, d); }
constexpr u32 std_(u32 rs, u32 ra, i32 d) { return d_form(62, rs, ra, d); }
constexpr u32 ld(u32 rt, u32 ra, i32 d) { return d_form(58, rt, ra, d); }
constexpr u32 lfs(u32 rt, u32 ra, i32 d) { return d_form(48, rt, ra, d); }
constexpr u32 cmpwi6(u32 ra, i32 v) { return d_form(11, 6 << 2, ra, v); }
constexpr u32 beq6(i32 d) { return 16u << 26 | 12u << 21 | 26u << 16 | (static_cast<u32>(d) & 0xfffc); }
constexpr u32 bne6(i32 d) { return 16u << 26 | 4u << 21 | 26u << 16 | (static_cast<u32>(d) & 0xfffc); }
constexpr u32 bdnz(i32 d) { return 16u << 26 | 16u << 21 | (static_cast<u32>(d) & 0xfffc); }
constexpr u32 b(i32 d) { return 18u << 26 | (static_cast<u32>(d) & 0x3fffffc); }
constexpr u32 bl(i32 d) { return b(d) | 1; }
constexpr u32 HOST_CALL = 1u << 26;
constexpr u32 BLR = 0x4e800020, MFLR12 = 0x7d8802a6, MTLR12 = 0x7d8803a6, SYNC = 0x7c0004ac, LOW_PRIORITY = 0x7c210b78, MFTB3 = 0x7c6c42e6, SC = 0x44000002;
constexpr u32 lwarx(u32 rt, u32 rb) { return 31u << 26 | rt << 21 | rb << 11 | 20 << 1; }

constexpr u32 CODE = 0x1000, DATA = 0x4000, STACK = 0x7f00, DEVICE = 0x8000;

struct machine {
    std::vector<u8> ram = std::vector<u8>(0x10000);
    PPC::core c;
    wait_loop loop;
    u32 kept{~0u}; // a page refused as one whose bytes are still the GPU's
    u32 call_word{}, call_displaced{}; // a park's host call in the code, and the instruction under it
    u32 most{wait_loop::MOST_STEPS};
    machine() {
        c.mem.ctx = this;
        c.mem.read = [](void *m, u64 ea, u32 n) { return wait_loop::value_at(static_cast<machine *>(m)->ram.data(), static_cast<u32>(ea), n); };
        c.mem.write = [](void *m, u64 ea, u32 n, u64 v) { static_cast<machine *>(m)->put(static_cast<u32>(ea), n, v); };
        c.mem.fetch = [](void *m, u64 ea) { return static_cast<u32>(wait_loop::value_at(static_cast<machine *>(m)->ram.data(), static_cast<u32>(ea), 4)); };
        c.own_time = false;
        c.regs.gpr[1] = STACK;
    }
    void put(u32 at, u32 n, u64 v) {
        for (u32 k = 0; k < n; ++k) ram[at + k] = static_cast<u8>(v >> (8 * (n - 1 - k)));
    }
    void code(u32 at, std::initializer_list<u32> words) {
        for (u32 w : words) put(at, 4, w), at += 4;
    }
    // The thread run for real for a while from `at`, so that it stands in its loop's middle.
    void run(u32 at, u64 steps) {
        c.regs.pc = at;
        c.run(steps);
    }
    bool look() {
        const auto before = ram;
        const u64 pc = c.regs.pc, r1 = c.regs.gpr[1], lr = c.regs.lr;
        const bool waits = loop.look(c, {this, ram.data(),
                                         [](void *self, u64 ea, bool, bool, u32 &physical) {
                                             physical = static_cast<u32>(ea);
                                             return ea < 0x10000 && ea != DEVICE && ea != static_cast<machine *>(self)->kept;
                                         },
                                         [](void *self, u32 word, u32 &number) -> u32 {
                                             const auto &m = *static_cast<machine *>(self);
                                             number = 5;
                                             return word == m.call_word ? m.call_displaced : 0;
                                         }},
                                     most);
        expect("a look changes neither RAM nor the thread", ram == before && pc == c.regs.pc && r1 == c.regs.gpr[1] && lr == c.regs.lr);
        return waits;
    }
    [[nodiscard]] bool watches(u32 at) const {
        for (u32 n = 0; n < loop.count; ++n)
            if (loop.words[n].physical <= at && at < loop.words[n].physical + loop.words[n].bytes) return (loop.lines & wait_loop::line_bit(at)) != 0;
        return false;
    }
};

// while (*p) {} with a priority hint before it: Call of Duty 2's main thread, waiting for its other one.
void tight() {
    machine m;
    m.code(CODE, {LOW_PRIORITY, lwz(10, 9, 0), cmpwi6(10, 0), bne6(-8), SC});
    m.c.regs.gpr[9] = DATA;
    m.put(DATA, 4, 1);
    for (u64 steps : {5, 6, 7, 50, 51, 52}) { // (past its first round, which finds the registers as the code before left them)
        m.run(CODE, steps);
        check("a load, a compare and a branch back", m.look(), true);
        expect("its word is watched", m.watches(DATA) && m.loop.holds(m.ram.data()));
        expect("its lowest address", m.loop.at == CODE + 4);
        expect("its compare is where a park's call may stand", m.loop.site.found && m.loop.site.ea == CODE + 8 && m.loop.site.op == cmpwi6(10, 0) && !m.loop.sited);
    }
    {
        // The call over the compare: the round goes through it as through the compare; any other host call ends the look.
        machine p;
        p.code(CODE, {LOW_PRIORITY, lwz(10, 9, 0), HOST_CALL | 77, bne6(-8), SC});
        p.c.regs.gpr[9] = DATA, p.put(DATA, 4, 1);
        p.c.regs.gpr[10] = 1, p.c.regs.crf[6] = 4; // (as the call leaves them: the compare run)
        p.c.regs.pc = CODE + 12;
        check("another host call in the round", p.look(), false);
        p.call_word = HOST_CALL | 77, p.call_displaced = cmpwi6(10, 0);
        check("its own park's call in the round", p.look(), true);
        expect("the call is known, and no second place asked for", p.loop.sited == 6 && !p.loop.site.found);
        p.most = 2;
        check("a round longer than the steps allowed", p.look(), false);
    }
    m.put(DATA, 4, 0);
    expect("the word changed: seen", !m.loop.holds(m.ram.data()));
    check("the word cleared", m.look(), false);
    m.put(DATA, 4, 1);
    m.kept = DATA;
    check("its word on a page still the GPU's", m.look(), false);
    m.kept = ~0u;
    m.c.regs.reserved = true;
    check("a reservation held", m.look(), false);
}

// Two words polled by calls with frames of their own, one helper called twice a round: Call of Duty 2's renderer.
void calls() {
    machine m;
    m.code(CODE, {MFLR12, std_(12, 1, -8), stwu(1, 1, -96), addi(31, 0, DATA),
                  addi(3, 31, 0), bl(0x100 - 0x14), cmpwi6(3, 0), bne6(0x14), addi(3, 31, 0x40), bl(0x100 - 0x24), cmpwi6(3, 0), beq6(-0x1c), SC});
    m.code(CODE + 0x100, {MFLR12, stw(12, 1, -8), std_(30, 1, -24), stwu(1, 1, -112), addi(30, 3, 0), lwz(3, 30, 4), SYNC,
                          addi(1, 1, 112), lwz(12, 1, -8), MTLR12, ld(30, 1, -24), BLR});
    for (u64 steps = 200; steps < 240; ++steps) {
        m.run(CODE, steps);
        m.c.regs.pc &= ~u64{3};
        check("two words polled by calls", m.look(), true);
        expect("both are watched", m.watches(DATA + 4) && m.watches(DATA + 0x44));
        // Wherever the thread stands (in the helper too), the place is one of the loop's own function, none of the helper's
        // (whose `addi 30,3,0` could stand under a call as well).
        expect("the call's place is in the loop's own function", m.loop.site.found && m.loop.site.ea >= CODE + 0x10 && m.loop.site.ea <= CODE + 0x28);
        m.c.regs.gpr[1] = STACK;
    }
    m.run(CODE, 200);
    m.put(DATA + 0x44, 4, 7);
    check("the second one set", m.look(), false);
}

void at_work() {
    {
        machine m;
        m.code(CODE, {addi(3, 3, 1), lwz(10, 9, 0), cmpwi6(10, 0), bne6(-12), SC});
        m.c.regs.gpr[9] = DATA, m.put(DATA, 4, 1);
        m.run(CODE, 40);
        check("a loop that counts its rounds", m.look(), false);
        expect("it did not come round", !m.loop.refused_op);
    }
    {
        machine m;
        m.code(CODE, {lwz(10, 9, 0), cmpwi6(10, 0), beq6(8), bdnz(-12), SC});
        m.c.regs.gpr[9] = DATA, m.put(DATA, 4, 1), m.c.regs.ctr = 100000;
        m.run(CODE, 40);
        check("a wait that gives up by CTR", m.look(), false);
    }
    {
        machine m; // a copy, a word a round
        m.code(CODE, {lwz(10, 9, 0), stw(10, 8, 0), addi(9, 9, 4), addi(8, 8, 4), b(-16)});
        m.c.regs.gpr[9] = DATA, m.c.regs.gpr[8] = DATA + 0x800;
        m.run(CODE, 40);
        check("a copy", m.look(), false);
    }
    for (const auto &[what, word] : std::initializer_list<std::pair<const char *, u32>>{
             {"the time base read", MFTB3}, {"a load-and-reserve", lwarx(5, 9)}, {"a system call", SC}, {"a floating-point load", lfs(1, 9, 0)}, {"an unknown word", 0}}) {
        machine m;
        m.code(CODE, {lwz(10, 9, 0), word, cmpwi6(10, 0), bne6(-12)});
        m.c.regs.gpr[9] = DATA, m.put(DATA, 4, 1);
        m.c.regs.pc = CODE;
        check(what, m.look(), false);
        expect("it says which word", m.loop.refused_op == word && m.loop.refused_at == CODE + 4);
    }
    {
        machine m;
        m.code(CODE, {lwz(10, 9, 0), cmpwi6(10, 0), bne6(-8)});
        m.c.regs.gpr[9] = DEVICE, m.c.regs.pc = CODE;
        check("a device's register polled", m.look(), false);
    }
}

// *q = 1; while (*p) again: another thread may clear q and wait for it to be set again.
void stores() {
    machine m;
    m.code(CODE, {stw(8, 7, 0), lwz(10, 9, 0), cmpwi6(10, 0), bne6(-12), SC});
    m.c.regs.gpr[7] = DATA + 0x100, m.c.regs.gpr[8] = 1, m.c.regs.gpr[9] = DATA;
    m.put(DATA, 4, 1);
    m.run(CODE, 41);
    check("a word stored again each round", m.look(), true);
    expect("it is watched as well", m.watches(DATA + 0x100) && m.watches(DATA));
    m.put(DATA + 0x100, 4, 0);
    expect("cleared by another thread: seen", !m.loop.holds(m.ram.data()));
    check("and not taken for a wait till it is stored", m.look(), false);

    machine n; // a word stored and read back each round, a byte of it at a time
    n.code(CODE, {stw(8, 7, 0), d_form(34, 10, 7, 3), cmpwi6(10, 0), bne6(-12), SC});
    n.c.regs.gpr[7] = DATA, n.c.regs.gpr[8] = 1;
    for (u64 steps : {40, 41, 42, 43}) {
        n.run(CODE, steps);
        check("a load of part of what the round stored", n.look(), true);
    }
    n.c.regs.gpr[8] = 2;
    n.run(CODE, 41);
    n.put(DATA, 4, 1); // (another thread's store over it)
    check("what it stored, no longer there", n.look(), false);
}
} // namespace

int main() {
    tight();
    calls();
    at_work();
    stores();
    if (failures) {
        std::printf("%d failures\n", failures);
        return 1;
    }
    std::printf("xbox360-wait-loop-tests: all passed\n");
    return 0;
}
