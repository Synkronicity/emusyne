// The SMC's clock interrupt, by which the kernel keeps time: one for every millisecond, those of a late step of the
// machine's timeline made up as the kernel arms the clock again.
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
    std::printf("%s\n", failures ? "FAILED" : "all passed");
    return failures != 0;
}
