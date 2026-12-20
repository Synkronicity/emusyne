// The Xbox 360 audio controller's engines (system/xbox360/xbox360_audio.h) over a descriptor ring
// in flat memory, as the 4532 kernel drives them: started at descriptor 0, a descriptor's bytes
// played at 192,000 a second of 3.2 GHz machine time, "done" and the interrupt when one finishes,
// waiting at the last valid descriptor until +0x4 moves it on, the status bits cleared by writing
// them back, and "stopped" when bit 24 is cleared.
#include <cstdio>
#include <cstring>
#include <vector>

#include "system/xbox360/xbox360_audio.h"

namespace {

int failures = 0;
void check(bool ok, const char *what) {
    if (!ok) {
        ++failures;
        std::printf("FAIL: %s\n", what);
    }
}

std::vector<u8> ram(1 << 16);
bool read32(void *, u32 physical, u32 &value) {
    if (physical + 4 > ram.size()) return false;
    std::memcpy(&value, ram.data() + physical, 4);
    return true;
}
void put32(u32 at, u32 v) { std::memcpy(ram.data() + at, &v, 4); }

constexpr u64 CYCLES_PER_BYTE_X3 = 50000; // 3 bytes every 50,000 cycles
u64 cycles_for(u64 bytes) { return (bytes * CYCLES_PER_BYTE_X3 + 2) / 3; } // rounded up

u32 rd(XBOX360::AUDIO::core &a, u32 off, u64 now, const XBOX360::AUDIO::memory &m) {
    char why[200];
    u32 v = 0;
    if (!a.read(off, v, now, m, why, sizeof why)) {
        std::printf("read +0x%x refused: %s\n", off, why);
        ++failures;
    }
    return v;
}
void wr(XBOX360::AUDIO::core &a, u32 off, u32 v, u64 now, const XBOX360::AUDIO::memory &m) {
    char why[200];
    if (!a.write(off, v, now, m, why, sizeof why)) {
        std::printf("write +0x%x refused: %s\n", off, why);
        ++failures;
    }
}

} // namespace

int main() {
    const XBOX360::AUDIO::memory m{nullptr, read32};
    // 32 descriptors of 0x300 bytes at 0x1000.
    for (u32 i = 0; i < 32; ++i) {
        put32(0x1000 + i * 8, 0x8000 + i * 0x300);
        put32(0x1000 + i * 8 + 4, 0x80000000u | 0x300);
    }
    XBOX360::AUDIO::core a;
    a.reset();
    check(rd(a, 0x4, 0, m) == 0, "position at power-on: descriptor 0, last valid 0, nothing left");
    wr(a, 0x0, 0x1000, 0, m);
    wr(a, 0x8, 0x1e000000, 0, m); // enables, not running
    wr(a, 0x8, 0x1f000000, 100, m); // running
    check(rd(a, 0x4, 100, m) == (0x300u << 16), "started: descriptor 0, its 0x300 bytes left");
    check(rd(a, 0x4, 100 + cycles_for(0x100), m) == (0x200u << 16), "0x100 bytes later, 0x200 left");
    check(!a.irq(), "no interrupt before a descriptor finishes");

    // Descriptor 0 is the last valid one: the engine finishes it and waits, done and waiting set.
    const u64 t1 = 100 + cycles_for(0x300);
    const u32 c1 = rd(a, 0x8, t1, m);
    check((c1 & 0xc) == 0xc && a.irq(), "descriptor 0 finished: done and waiting, the interrupt up");
    check(rd(a, 0x4, t1 + cycles_for(0x1000), m) == 0, "waiting at the last valid descriptor: nothing moves");

    // The kernel's interrupt: last valid one behind the read index, then the control written back.
    wr(a, 0x4, 31u << 8, t1 + cycles_for(0x1000), m);
    wr(a, 0x8, c1, t1 + cycles_for(0x1000), m);
    check(!a.irq() && !(rd(a, 0x8, t1 + cycles_for(0x1000), m) & 0xc), "written back: the status bits clear");
    const u64 t2 = t1 + cycles_for(0x1000);
    check(rd(a, 0x4, t2, m) == (1u | (31u << 8) | (0x300u << 16)), "moved on: descriptor 1, last valid 31");
    check(rd(a, 0x4, t2 + cycles_for(0x300 * 3 + 0x10), m) == (4u | (31u << 8) | (0x2f0u << 16)),
          "three descriptors later: descriptor 4, 0x10 into it");
    check(a.irq(), "a descriptor finished: the interrupt up again");

    // Stopping: bit 24 cleared sets "stopped" (bit 0), cleared by writing it back.
    const u64 t3 = t2 + cycles_for(0x300 * 3 + 0x10);
    wr(a, 0x8, 0x1e000000, t3, m);
    check(rd(a, 0x8, t3, m) & 1, "stopped: bit 0 set");
    wr(a, 0x8, 0x1e000001, t3, m);
    check(!(rd(a, 0x8, t3, m) & 1), "bit 0 written back: clear");

    // A host stall inside the kernel's interrupt: it read "finished" and the position, set the last
    // valid descriptor one behind it, then stalled while machine time ran on past the whole ring
    // before its write-back. The engine holds 16 descriptors past the unanswered interrupt instead
    // of reaching the last valid one (where the write-back would clear "finished" and leave
    // "waiting": the kernel's next interrupt then does nothing, and its submit waits for ever).
    {
        XBOX360::AUDIO::core b;
        b.reset();
        wr(b, 0x0, 0x1000, 0, m);
        wr(b, 0x4, 31u << 8, 0, m);
        wr(b, 0x8, 0x1f000000, 0, m);
        const u64 s1 = cycles_for(0x300 * 5 + 0x10);
        const u32 c = rd(b, 0x8, s1, m);
        const u32 idx = rd(b, 0x4, s1, m) & 31;
        check((c & 0x8) && idx == 5, "five descriptors played, \"finished\" unanswered since the first");
        wr(b, 0x4, ((idx - 1) & 31) << 8, s1, m);
        const u64 s2 = s1 + cycles_for(0x300 * 40);
        check((rd(b, 0x4, s2, m) & 31) == 17 && b.engines[0].holds == 1,
              "the interrupt unanswered through 16 more descriptors: held at descriptor 17");
        wr(b, 0x8, c, s2, m);
        const u32 c2 = rd(b, 0x8, s2, m);
        check(!(c2 & 0xc) && !b.engines[0].waiting, "the write-back: no status left, not waiting");
        check((rd(b, 0x4, s2 + cycles_for(0x300), m) & 31) == 18 && (rd(b, 0x8, s2 + cycles_for(0x300), m) & 0x8),
              "plays on from where it held: the next descriptor finished, the interrupt up");
    }

    if (failures) {
        std::printf("xbox360-audio-tests: %d failed\n", failures);
        return 1;
    }
    std::printf("xbox360-audio-tests: all passed\n");
    return 0;
}
