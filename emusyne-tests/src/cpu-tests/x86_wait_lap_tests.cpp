// Loops passed over where a run slice starts (ci/wait_laps.inc), against the same slices run in full: after each
// slice the two CPUs, stepped an instruction at a time, have the same registers, flags, memory and clock.
#include "component/cpu/x86/x86.h"
#include <cstdio>
#include <cstring>
#include <memory>
#include <vector>

namespace X86 {
template<variants V> struct x86_region_test_access {
    static void skip(core<V> &cpu, u64 &ticks, u64 deadline) {
        cpu.cached_chain_deadline = deadline;
        cpu.skip_wait_laps(&ticks);
    }
};
} // namespace X86

namespace {
constexpr u32 memory_size = 1u << 20;
constexpr u32 code = 0x1000, callee = 0x3ff8, polled = 0x8000, pointer = 0x8010, other = 0x8020, stack = 0x9000;
unsigned failures{}, checks{};

struct machine {
    std::vector<u8> ram = std::vector<u8>(memory_size);
    X86::core<X86::v80686_p3> cpu;
    u64 ticks{};

    explicit machine(bool skips) {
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
        cpu.wait_loops_idle = skips;
    }

    void poke(u32 at, u32 value) { std::memcpy(ram.data() + at, &value, 4); }
    void place(u32 at, const std::vector<u8> &bytes) { std::memcpy(ram.data() + at, bytes.data(), bytes.size()); }

    void run(u64 length) {
        const u64 deadline = ticks + length;
        if (cpu.wait_loops_idle) X86::x86_region_test_access<X86::v80686_p3>::skip(cpu, ticks, deadline);
        while (ticks < deadline) ticks += cpu.step();
    }
};

bool same(const machine &a, const machine &b) {
    const auto &x = a.cpu.regs, &y = b.cpu.regs;
    return x.EAX == y.EAX && x.EBX == y.EBX && x.ECX == y.ECX && x.EDX == y.EDX && x.ESI == y.ESI && x.EDI == y.EDI &&
           x.ESP == y.ESP && x.EBP == y.EBP && x.EIP == y.EIP && x.F.CF == y.F.CF && x.F.ZF == y.F.ZF &&
           x.F.SF == y.F.SF && x.F.OF == y.F.OF && a.ticks == b.ticks && a.cpu.cycles == b.cpu.cycles && a.ram == b.ram;
}

void check(const char *name, const std::vector<u8> &loop, const std::vector<u8> &called, bool waits) {
    // A core is too big for a stack.
    const auto full_owner = std::make_unique<machine>(false), skipping_owner = std::make_unique<machine>(true);
    machine &full = *full_owner, &skipping = *skipping_owner;
    for (machine *m : {&full, &skipping}) {
        m->place(code, loop);
        m->place(callee, called);
        m->poke(pointer, polled);
        m->poke(other, callee);
        m->cpu.regs.EBX = 5;
        m->cpu.regs.EDI = other + 0x10;
        m->poke(other + 0x10, ~0u);
    }
    u32 random = 12345;
    const auto next = [&] { return random = random * 1664525u + 1013904223u; };
    bool equal = true;
    for (u32 slice = 0; slice < 400 && equal; ++slice) {
        const u64 length = 1 + (next() >> 8) % (slice % 5 ? 20000 : 300);
        const u32 event = (next() >> 12) & 7, value = next();
        for (machine *m : {&full, &skipping}) {
            m->run(length);
            // What an event does: a stack's dead words overwritten, a word the loop reads changed and not.
            if (event < 3) for (u32 n = 1; n < 24; ++n) m->poke(m->cpu.regs.ESP - 4 * n, value + n);
            if (event == 3) m->poke(polled + 8, value);
        }
        equal = same(full, skipping);
        ++checks;
        if (!equal)
            std::fprintf(stderr, "%s: slice %u differs: eip %08x %08x, eax %08x %08x, ticks %llu %llu\n", name, slice,
                         full.cpu.regs.EIP, skipping.cpu.regs.EIP, full.cpu.regs.EAX, skipping.cpu.regs.EAX,
                         static_cast<unsigned long long>(full.ticks), static_cast<unsigned long long>(skipping.ticks));
    }
    const u64 share = skipping.ticks ? skipping.cpu.wait_idle_ticks * 100 / skipping.ticks : 0;
    if (!equal || (waits ? share < 50 : skipping.cpu.wait_idles != 0)) {
        std::fprintf(stderr, "%s: %s, %llu%% passed over in %llu slices\n", name, equal ? "equal" : "differs",
                     static_cast<unsigned long long>(share), static_cast<unsigned long long>(skipping.cpu.wait_idles));
        ++failures;
    }
    ++checks;
}
} // namespace

int main() {
    const auto word = [](u32 value) {
        return std::vector<u8>{static_cast<u8>(value), static_cast<u8>(value >> 8), static_cast<u8>(value >> 16),
                               static_cast<u8>(value >> 24)};
    };
    const auto join = [](std::initializer_list<std::vector<u8>> parts) {
        std::vector<u8> all;
        for (const auto &p : parts) all.insert(all.end(), p.begin(), p.end());
        return all;
    };
    const auto call_from = [&](u32 at) { return join({{0xe8}, word(callee - (at + 5))}); };
    // push 0; push edi; push ebx; call; cmp dword [edi],-1; je: a test asked until it answers, its frame and all,
    // the callee's code over a page's end.
    check("asked until it answers",
          join({{0x6a, 0x00, 0x57, 0x53}, call_from(code + 4), {0x83, 0x3f, 0xff, 0x74, 0xf2, 0xeb, 0xfe}}),
          join({{0x8b, 0x44, 0x24, 0x04, 0x8b, 0x0d}, word(pointer), {0x8b, 0xd0, 0xc1, 0xea, 0x08, 0x25, 0xff, 0, 0, 0,
                0x56, 0x8b, 0x71, 0x08, 0xc1, 0xe0, 0x04, 0x8b, 0x51, 0x0c, 0x03, 0xc6, 0x83, 0xfa, 0xff, 0x5e,
                0xb8, 0x28, 0x08, 0x76, 0x88, 0xc2, 0x0c, 0x00}}), true);
    // mov ecx,[pointer]; call; test eax,eax; je. Callee: mov eax,[ecx]; ret
    check("a method", join({{0x8b, 0x0d}, word(pointer), call_from(code + 6), {0x85, 0xc0, 0x74, 0xf1, 0xeb, 0xfe}}),
          {0x8b, 0x01, 0xc3}, true);
    // mov eax,[pointer]; push eax; call; add esp,4; test al,al; je. Callee: push ebp; mov ebp,esp; mov eax,[ebp+8];
    // mov eax,[eax]; neg; sbb eax,eax; leave; ret
    check("a frame", join({{0xa1}, word(pointer), {0x50}, call_from(code + 6), {0x83, 0xc4, 0x04, 0x84, 0xc0, 0x74, 0xee, 0xeb, 0xfe}}),
          {0x55, 0x8b, 0xec, 0x8b, 0x45, 0x08, 0x8b, 0x00, 0xf7, 0xd8, 0x1b, 0xc0, 0xc9, 0xc3}, true);
    // call [other]; movzx ecx,al; test ecx,ecx; jne near. Callee: cmp dword [polled],0; setne al; ret
    check("through a pointer", join({{0xff, 0x15}, word(other), {0x0f, 0xb6, 0xc8, 0x85, 0xc9, 0x0f, 0x84}, word(static_cast<u32>(-17)),
          {0xeb, 0xfe}}), join({{0x83, 0x3d}, word(polled), {0x00, 0x0f, 0x95, 0xc0, 0xc3}}), true);
    // The callee counts in memory.
    check("a counter in memory", join({call_from(code), {0x83, 0x3d}, word(polled), {0x00, 0x74, 0xf2, 0xeb, 0xfe}}),
          join({{0xff, 0x05}, word(polled + 0x40), {0xc3}}), false);
    // The loop counts in a register.
    check("a counter in a register", join({{0x46}, call_from(code + 1), {0x83, 0x3d}, word(polled), {0x00, 0x74, 0xf1, 0xeb, 0xfe}}),
          {0xc3}, false);
    // mov eax,[esp-4]; inc eax; push eax; pop ecx; cmp dword [polled],0; je: it counts below the stack's end.
    check("a counter below the stack", join({{0x8b, 0x44, 0x24, 0xfc, 0x40, 0x50, 0x59, 0x83, 0x3d}, word(polled), {0x00, 0x74, 0xf0, 0xeb, 0xfe}}),
          {0xc3}, false);
    // xor esi,1 each lap: back where it was every second lap.
    check("a toggle", join({{0x83, 0xf6, 0x01}, call_from(code + 3), {0x83, 0x3d}, word(polled), {0x00, 0x74, 0xef, 0xeb, 0xfe}}),
          {0xc3}, false);
    // rdtsc
    check("a clock", join({{0x0f, 0x31, 0x83, 0x3d}, word(polled), {0x00, 0x74, 0xf5, 0xeb, 0xfe}}), {0xc3}, false);
    std::printf("x86 wait laps: %u checks, %u failures\n", checks, failures);
    return failures ? 1 : 0;
}
