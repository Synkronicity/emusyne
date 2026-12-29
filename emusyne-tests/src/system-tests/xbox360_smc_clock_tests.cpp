// The SMC's clock interrupt, by which the kernel keeps time: one for every millisecond, those of a late step of the
// machine's timeline made up as the kernel arms the clock again. And its replies' interrupt: one for each.
#include <cstdio>
#include "system/xbox360/xbox360_smc.h"

namespace {
int failures = 0;
void check(bool ok, const char *what) {
    if (!ok) ++failures;
    std::printf("%s: %s\n", ok ? "pass" : "FAIL", what);
}
} // namespace

int main() {
    static XBOX360::SMC::core smc;
    char why[200];
    const auto write = [&](u32 offset, u32 value) { return smc.write(offset, value, why, sizeof why); };
    // The kernel's handler: arms the clock again; true where that raised the next interrupt.
    const auto arm = [&] {
        write(0x6c, smc.CLOCK_ARMED);
        const bool raised = smc.clock_raise;
        smc.clock_raise = false;
        return raised;
    };
    smc.reset();
    check(!smc.clock_tick(5) && !smc.clock_owed, "not enabled: no interrupt, none owed");
    write(0x64, smc.CLOCK_ENABLED);
    check(!arm(), "armed with none owed: no interrupt");
    check(smc.clock_tick() && !arm(), "a millisecond: one interrupt, none after it");
    u32 fired = smc.clock_tick(15);
    while (arm()) ++fired;
    check(fired == 15, "fifteen at once: fifteen interrupts");
    check(smc.clock_tick(3), "three more, the first fires");
    check(!smc.clock_tick(4), "four passed before the kernel arms it: none meanwhile");
    fired = 1;
    while (arm()) ++fired;
    check(fired == 7, "then every one of them, the first three and the four");
    check(smc.elapsed_ms == 5 + 1 + 15 + 3 + 4, "the real-time clock counts every millisecond");
    smc.clock_tick(1'000'000);
    check(smc.clock_owed <= smc.CLOCK_OWED_MOST, "a long stop is not played back whole");

    // Its replies: each with an interrupt of its own, the second of two questions' only once the first's is taken.
    smc.reset();
    const auto ask = [&](u32 command) { return write(0x84, 4) && write(0x80, command) && write(0x84, 0); };
    const auto raised = [&] {
        const bool r = smc.smi_raise;
        smc.smi_raise = false;
        return r;
    };
    // The kernel's DPC: one message, its first byte.
    const auto take = [&]() -> u32 {
        u32 v{}, first{};
        if (!smc.read(0x94, v, why, sizeof why) || !(v & 4) || !write(0x94, 4)) return ~0u;
        for (u32 i = 0; i < 4; ++i) {
            smc.read(0x90, v, why, sizeof why);
            if (!i) first = v & 0xff;
        }
        write(0x94, 0);
        return first;
    };
    check(ask(0x0a) && !raised() && take() == 0x0a && !raised(), "a reply while they are off: no interrupt");
    write(0x5c, 0xc);
    check(!raised(), "turned on with none there: no interrupt");
    check(ask(0x0a) && raised() && take() == 0x0a && !raised(), "one question: one interrupt");
    check(ask(0x90) && raised() && ask(0x0a) && !raised(), "two questions at once: one interrupt so far");
    write(0x58, smc.SMI_PENDING);
    check(take() == 0x83 && raised(), "the first reply taken: the second's interrupt");
    check(take() == 0x0a && !raised() && take() == ~0u, "the second taken: none left");
    write(0x5c, 0);
    check(ask(0x0a) && !raised(), "off again: no interrupt");
    write(0x5c, 0xc);
    check(raised() && take() == 0x0a, "turned on with one there: its interrupt");
    std::printf("%s\n", failures ? "FAILED" : "all passed");
    return failures != 0;
}
