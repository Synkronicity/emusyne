// Waits around a call, as the CFG finds them (decode/wait_calls.inc): what is one, for the cycles a lap takes when
// the CPU is stepped around it (and each lap on unchanged memory leaves the machine as the one before), and what is
// not. No JIT, no EL1.
#include "component/cpu/x86/x86.h"
#include <cstdio>
#include <cstring>
#include <memory>
#include <set>
#include <vector>

namespace X86 {
template<variants V> struct x86_region_test_access {
    // The waiting lap's cycles, else 0. `back`: shape B, the call at `closing` returns there (and comes back to `entry`).
    static u32 cost(core<V> &cpu, u32 head, u32 closing, u32 back = 0, u32 entry = 0, const char **why = nullptr) {
        typename core<V>::wait_code code;
        u32 calls = 0;
        const char *reason = nullptr;
        const u32 found = cpu.wait_call_cost({head, closing, back ? entry : 0, back, back != 0}, code, calls, reason)[0];
        if (why) *why = reason;
        return found;
    }
};
} // namespace X86

namespace {
using Bytes = std::vector<u8>;
constexpr u32 memory_size = 1u << 20;
constexpr u32 code = 0x1000, callee = 0x3ff8, second = 0x5000, polled = 0x8000, pointer = 0x8010, other = 0x8020, stack = 0x9000;
unsigned failures{}, checks{};

struct machine {
    Bytes ram = Bytes(memory_size);
    X86::core<X86::v80686_p3> cpu;

    machine() {
        cpu.bus_ptr = this;
        cpu.read8 = [](void *p, u32 at) -> u8 { return at < memory_size ? static_cast<machine *>(p)->ram[at] : 0xff; };
        cpu.write8 = [](void *p, u32 at, u8 value) { if (at < memory_size) static_cast<machine *>(p)->ram[at] = value; };
        cpu.fast_ram = ram.data();
        cpu.fast_ram_limit = memory_size;
        cpu.fast_ram_hole_begin = cpu.fast_ram_hole_end = 0;
        cpu.regs.F.unpack(2);
        cpu.regs.CR0 = 1;
        cpu.regs.CS = 8;
        cpu.regs.SS = cpu.regs.DS = cpu.regs.ES = 0x10;
        cpu.regs.EIP = code;
        cpu.regs.ESP = stack;
        for (auto &seg : cpu.segd) {
            seg.base = 0;
            seg.limit = 0xffff'ffffu;
            seg.db = seg.wr = seg.valid = true;
            seg.ed = false;
            seg.pl = 0;
        }
        cpu.regs.EBX = 5;
        cpu.regs.EDI = other + 0x10;
        poke(other + 0x10, ~0u);
        poke(pointer, polled);
        poke(other, callee);
    }

    void poke(u32 at, u32 value) { std::memcpy(ram.data() + at, &value, 4); }
    void place(u32 at, const Bytes &bytes) { std::memcpy(ram.data() + at, bytes.data(), bytes.size()); }
    u32 lap() { // from the head around to it
        u32 ticks = 0;
        for (u32 n = 0; n < 200; ++n) {
            ticks += cpu.step();
            if (cpu.regs.EIP == code) return ticks;
        }
        return 0;
    }
    [[nodiscard]] std::array<u32, 8> registers() const {
        const auto &r = cpu.regs;
        return {r.EAX, r.ECX, r.EDX, r.EBX, r.ESP, r.EBP, r.ESI, r.EDI};
    }
};

// The conditional jump that ends the loop is its last instruction before EB FE.
u32 closing_of(const Bytes &loop) {
    return code + static_cast<u32>(loop.size()) - 2 - (loop[loop.size() - 8] == 0x0f ? 6 : 2);
}

void wait(const char *name, const Bytes &loop, const Bytes &called, const Bytes &called_too = {}) {
    const auto m = std::make_unique<machine>();
    m->place(code, loop);
    m->place(callee, called);
    if (!called_too.empty()) m->place(second, called_too);
    const u32 found = X86::x86_region_test_access<X86::v80686_p3>::cost(m->cpu, code, closing_of(loop));
    const u32 first = m->lap(), next = m->lap();
    const auto registers = m->registers();
    const Bytes memory = m->ram;
    const u32 last = m->lap();
    ++checks;
    if (!found || found != next || next != last || m->registers() != registers || m->ram != memory) {
        std::fprintf(stderr, "%s: found %u, laps of %u, %u and %u, %s\n", name, found, first, next, last,
                     m->registers() == registers && m->ram == memory ? "all alike" : "not alike");
        ++failures;
    }
}

void none(const char *name, const Bytes &loop, const Bytes &called, const char *expected = nullptr) {
    const auto m = std::make_unique<machine>();
    m->place(code, loop);
    m->place(callee, called);
    const char *why = nullptr;
    const u32 found = X86::x86_region_test_access<X86::v80686_p3>::cost(m->cpu, code, closing_of(loop), 0, 0, &why);
    ++checks;
    if (found) {
        std::fprintf(stderr, "%s: taken for a wait of %u\n", name, found);
        ++failures;
    } else if (expected && (!why || std::strcmp(why, expected))) {
        std::fprintf(stderr, "%s: turned down for %s, not %s\n", name, why ? why : "nothing", expected);
        ++failures;
    }
}
// B, a frame limiter's shape: while (now < end) { body; now = callee(); }, the lap from the callee round to the call.
// head: mov edx,[ebp-12]; cmp edx,[ebp-4]; jl body; jmp $; body: ...; call callee; mov [ebp-12],eax; jmp head.
void limiter(const char *name, const std::vector<Bytes> &body, const Bytes &called, bool waits, const char *expected = nullptr) {
    const auto m = std::make_unique<machine>();
    Bytes loop{0x8b, 0x55, 0xf4, 0x3b, 0x55, 0xfc, 0x7c, 0x02, 0xeb, 0xfe};
    for (const auto &instruction : body) loop.insert(loop.end(), instruction.begin(), instruction.end());
    const u32 closing = code + static_cast<u32>(loop.size()), entry = closing + 5;
    const u32 relative = callee - entry;
    loop.insert(loop.end(), {0xe8, static_cast<u8>(relative), static_cast<u8>(relative >> 8), static_cast<u8>(relative >> 16),
                             static_cast<u8>(relative >> 24), 0x89, 0x45, 0xf4, 0xeb, static_cast<u8>(code - (entry + 5))});
    m->place(code, loop);
    m->place(callee, called);
    m->cpu.regs.EBP = stack + 0x40;
    m->poke(stack + 0x40 - 4, 0x7fff'ffffu); // the end, never reached
    m->poke(polled, 5);
    m->poke(polled + 4, 7);
    const char *why = nullptr;
    const u32 found = X86::x86_region_test_access<X86::v80686_p3>::cost(m->cpu, callee, closing, entry, code, &why);
    ++checks;
    if (!waits) {
        if (found || (expected && (!why || std::strcmp(why, expected)))) {
            std::fprintf(stderr, "%s: %s\n", name, found ? "taken for a wait" : why ? why : "turned down for nothing");
            ++failures;
        }
        return;
    }
    // Laps from the callee round: the third leaves all as the second did.
    const auto lap = [&] {
        u32 ticks = 0;
        for (u32 n = 0; n < 400; ++n) {
            ticks += m->cpu.step();
            if (m->cpu.regs.EIP == callee) return ticks;
        }
        return 0u;
    };
    (void)lap();
    (void)lap();
    const u32 next = lap();
    const auto registers = m->registers();
    const Bytes memory = m->ram;
    const u32 last = lap();
    if (!found || !next || found != next || next != last || m->registers() != registers || m->ram != memory) {
        std::fprintf(stderr, "%s: found %u (%s), laps of %u and %u, %s\n", name, found, why ? why : "", next, last,
                     m->registers() == registers && m->ram == memory ? "all alike" : "not alike");
        ++failures;
    }
}
} // namespace

int main() {
    const auto word = [](u32 value) {
        return Bytes{static_cast<u8>(value), static_cast<u8>(value >> 8), static_cast<u8>(value >> 16), static_cast<u8>(value >> 24)};
    };
    const auto join = [](std::initializer_list<Bytes> parts) {
        Bytes all;
        for (const auto &p : parts) all.insert(all.end(), p.begin(), p.end());
        return all;
    };
    const auto call = [&](u32 at, u32 to = callee) { return join({{0xe8}, word(to - (at + 5))}); };
    // cmp dword [polled],0; je head; jmp $
    const auto close = [&](u32 at) {
        return join({{0x83, 0x3d}, word(polled), {0x00, 0x74, static_cast<u8>(code - (at + 9)), 0xeb, 0xfe}});
    };
    // test eax,eax; je head; jmp $
    const auto close_eax = [&](u32 at) { return Bytes{0x85, 0xc0, 0x74, static_cast<u8>(code - (at + 4)), 0xeb, 0xfe}; };

    // Direct3D's GetVisibilityTestResult until it answers: arguments pushed, a register saved, two ways out of it,
    // one of which stores the answer; its code over a page's end.
    const Bytes asks = join({{0x6a, 0x00, 0x57, 0x53}, call(code + 4), {0x83, 0x3f, 0xff, 0x74, 0xf2, 0xeb, 0xfe}});
    const Bytes asked = join({{0x8b, 0x44, 0x24, 0x04, 0x8b, 0x0d}, word(pointer), {0x8b, 0xd0, 0xc1, 0xea, 0x08, 0x25, 0xff, 0, 0, 0,
        0x56, 0x8b, 0x71, 0x08, 0xc1, 0xe0, 0x04, 0x8b, 0x51, 0x0c, 0x03, 0xc6, 0x83, 0xfa, 0xff, 0x5e, 0x74, 0x09,
        0x8b, 0x4c, 0x24, 0x08, 0x89, 0x11, 0xc2, 0x0c, 0x00, 0xb8, 0x28, 0x08, 0x76, 0x88, 0xc2, 0x0c, 0x00}});
    {
        // It waits while the status reads FFFFFFFFh.
        const auto m = std::make_unique<machine>();
        m->place(code, asks);
        m->place(callee, asked);
        m->poke(polled + 0x0c, ~0u);
        const u32 found = X86::x86_region_test_access<X86::v80686_p3>::cost(m->cpu, code, closing_of(asks));
        (void)m->lap();
        const u32 lap = m->lap();
        ++checks;
        if (!found || found != lap) {
            std::fprintf(stderr, "asked until it answers: found %u, a lap of %u\n", found, lap);
            ++failures;
        }
    }
    // mov ecx,[pointer]; call. mov eax,[ecx]; ret
    wait("a method", join({{0x8b, 0x0d}, word(pointer), call(code + 6), close_eax(code + 11)}), {0x8b, 0x01, 0xc3});
    // The same, answering in AL alone. mov al,[ecx]; ret. test al,al
    wait("a byte", join({{0x8b, 0x0d}, word(pointer), call(code + 6), {0x84, 0xc0, 0x74, 0xf1, 0xeb, 0xfe}}), {0x8a, 0x01, 0xc3});
    // push ebp; mov ebp,esp; mov eax,[ebp+8]; mov eax,[eax]; neg; sbb eax,eax; leave; ret, its argument a constant
    wait("a frame", join({{0x68}, word(polled), call(code + 5), {0x83, 0xc4, 0x04}, close_eax(code + 13)}),
         {0x55, 0x8b, 0xec, 0x8b, 0x45, 0x08, 0x8b, 0x00, 0xf7, 0xd8, 0x1b, 0xc0, 0xc9, 0xc3});
    // push ebx; push esi; push edi; mov esi,[polled]; mov edi,esi; xor ebx,ebx; mov eax,edi; pop edi; pop esi; pop ebx; ret
    wait("saved registers", join({call(code), close_eax(code + 5)}),
         join({{0x53, 0x56, 0x57, 0x8b, 0x35}, word(polled), {0x8b, 0xfe, 0x33, 0xdb, 0x8b, 0xc7, 0x5f, 0x5e, 0x5b, 0xc3}}));
    // Two calls, the second from the first one's caller; the first calls it too.
    wait("two calls", join({call(code), call(code + 5, second), close_eax(code + 10)}), join({call(callee, second), {0xc3}}),
         join({{0xa1}, word(polled), {0xc3}}));
    // A long conditional jump back.
    wait("a long jump", join({call(code), {0x85, 0xc0, 0x0f, 0x84}, word(static_cast<u32>(-13)), {0xeb, 0xfe}}),
         join({{0xa1}, word(polled), {0xc3}}));
    // setne al; movzx
    wait("a set byte", join({call(code), close_eax(code + 5)}),
         join({{0x83, 0x3d}, word(polled), {0x00, 0x0f, 0x95, 0xc0, 0x0f, 0xb6, 0xc0, 0xc3}}));

    none("a counter in memory", join({call(code), close(code + 5)}), join({{0xff, 0x05}, word(polled + 0x40), {0xc3}}));
    none("a counter in a register", join({{0x46}, call(code + 1), close(code + 6)}), {0xc3});
    none("a register changed in the callee", join({call(code), close(code + 5)}), {0x8d, 0x76, 0x01, 0xc3});
    none("a counter below the stack", join({{0x8b, 0x44, 0x24, 0xf4, 0x40, 0x50, 0x59}, call(code + 7), close(code + 12)}), {0xc3});
    // What it stores it stores alike each time round: EAX as the lap began, or what it loaded.
    wait("a store", join({call(code), close(code + 5)}), join({{0xa3}, word(polled + 0x40), {0xc3}}));
    wait("a loaded argument", join({{0xa1}, word(polled + 4), {0x50}, call(code + 6), {0x59}, close(code + 12)}), {0xc3});
    none("a clock", join({call(code), close(code + 5)}), {0x0f, 0x31, 0xc3});
    none("an interrupt window", join({call(code), close(code + 5)}), {0xfb, 0xfa, 0xc3});
    // Through a fixed slot, as an import's thunk: the slot is part of what the unit depends on.
    wait("a call through memory", join({{0xff, 0x15}, word(other), close(code + 6)}), {0xc3});
    none("an SSE load", join({call(code), close(code + 5)}), join({{0xf3, 0x0f, 0x10, 0x05}, word(polled), {0xc3}}));
    // mov esi,ebp; mov ebp,edx; mov edx,[polled+4]: what is loaded takes laps to reach ESI.
    none("values passed along", join({call(code), close(code + 5)}),
         join({{0x8b, 0xf5, 0x8b, 0xea, 0x8b, 0x15}, word(polled + 4), {0xc3}}));
    // cmp dword [polled+8],0; jne +6; mov ecx,[polled+4]; ret; mov [polled+4],ecx; ret: two ways of the same cycles,
    // one of which stores.
    wait("another way of the same cycles", join({call(code), close(code + 5)}),
         join({{0x83, 0x3d}, word(polled + 8), {0x00, 0x75, 0x07, 0x8b, 0x0d}, word(polled + 4), {0xc3, 0x89, 0x0d}, word(polled + 4), {0xc3}}));
    // Two ways of the same cycles, one storing through a pointer it loaded: not told apart.
    none("an impure way of the same cycles", join({call(code), close(code + 5)}),
         join({{0x83, 0x3d}, word(polled + 8), {0x00, 0x75, 0x0d, 0x8b, 0x0d}, word(polled + 4), {0x8b, 0x15}, word(polled + 4),
               {0xc3, 0x8b, 0x0d}, word(pointer), {0x89, 0x01, 0xc3}}), "store-address");
    // The same with a longer way that works EAX back to itself, which is not known to settle: told apart.
    wait("a longer way that changes a register", join({call(code), close(code + 5)}),
         join({{0x83, 0x3d}, word(polled + 8), {0x00, 0x75, 0x07, 0x8b, 0x0d}, word(polled + 4), {0xc3, 0x40, 0x48, 0x40, 0x48, 0x89, 0x0d}, word(polled + 4), {0xc3}}));
    // A way that jumps through a slot back into itself goes round for ever on unchanged memory: never a lap.
    wait("a way round for ever", join({call(code), close(code + 5)}),
         join({{0x83, 0x3d}, word(polled + 8), {0x00, 0x75, 0x0b, 0xa1}, word(polled + 4), {0xa1}, word(polled + 4), {0xc3, 0xff, 0x25}, word(other)}));
    // The flags of the lap before.
    none("a read below the stack", join({{0x8b, 0x44, 0x24, 0xe0}, call(code + 4), close(code + 9)}), {0xc3});
    none("a jump on flags from before the head", join({{0x74, 0x00}, call(code + 2), close(code + 7)}), {0xc3});
    none("flags from before the head", join({{0x0f, 0x94, 0xc2, 0x0f, 0xb6, 0xd2}, call(code + 6), close(code + 11)}), {0xc3});

    // The frame limiter: prev = now; now = poll / 10000. The lap asks first and decides after, on what it asked.
    const Bytes divides = join({{0xa1}, word(polled), {0x33, 0xd2, 0xb9, 0x10, 0x27, 0, 0, 0xf7, 0xf1, 0xc3}});
    limiter("a frame limiter", {{0x8b, 0x45, 0xf4}, {0x89, 0x45, 0xf0}}, divides, true);
    // A multiply and a divide of what it loaded: mov eax,[polled]; mul dword [polled+4]; mov ecx,10000; div ecx.
    limiter("a multiply and a divide", {{0x8b, 0x45, 0xf4}, {0x89, 0x45, 0xf0}},
            join({{0xa1}, word(polled), {0xf7, 0x25}, word(polled + 4), {0xb9, 0x10, 0x27, 0, 0, 0xf7, 0xf1, 0xc3}}), true);
    // A chain: [ebp-20] = [ebp-16] = [ebp-12], each the lap before's.
    limiter("a copy chain", {{0x8b, 0x4d, 0xf0}, {0x89, 0x4d, 0xec}, {0x8b, 0x45, 0xf4}, {0x89, 0x45, 0xf0}}, divides, true);
    // The callee keeps a base the first time and returns the time since: a store on one way only.
    limiter("a base kept once", {{0x8b, 0x45, 0xf4}, {0x89, 0x45, 0xf0}},
            join({{0xa1}, word(polled), {0x80, 0x3d}, word(polled + 0x20), {0x00, 0x75, 0x0c, 0xa3}, word(polled + 0x24),
                  {0xc6, 0x05}, word(polled + 0x20), {0x01, 0x2b, 0x05}, word(polled + 0x24), {0xc3}}), true);
    // A count of laps: mov eax,[ebp-16]; inc eax; mov [ebp-16],eax.
    limiter("a counted lap", {{0x8b, 0x45, 0xf0}, {0x40}, {0x89, 0x45, 0xf0}}, divides, false, "counter");
    // Two places that swap each time round.
    limiter("a swap", {{0x8b, 0x45, 0xf0}, {0x8b, 0x4d, 0xec}, {0x89, 0x4d, 0xf0}, {0x89, 0x45, 0xec}}, divides, false,
            "counter");
    // A counter in the callee's global: inc dword [polled+0x40].
    limiter("a counter in the callee", {{0x8b, 0x45, 0xf4}, {0x89, 0x45, 0xf0}},
            join({{0xff, 0x05}, word(polled + 0x40), {0xa1}, word(polled), {0xc3}}), false, "counter");
    // A store through a pointer it loaded: where it goes is not known.
    limiter("a store through a pointer", {{0x8b, 0x45, 0xf4}, {0x89, 0x45, 0xf0}},
            join({{0x8b, 0x0d}, word(pointer), {0x89, 0x01, 0xa1}, word(polled), {0xc3}}), false, "store-address");
    std::printf("x86 wait calls: %u checks, %u failures\n", checks, failures);
    return failures ? 1 : 0;
}
