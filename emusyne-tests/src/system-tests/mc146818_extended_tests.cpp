#include "component/misc/mc146818/mc146818.h"

#include <array>
#include <cstdio>
#include <cstdlib>

namespace {
void require(bool ok, const char *why) {
    if (!ok) { std::fprintf(stderr, "mc146818-extended: %s\n", why); std::exit(1); }
}
}

int main() {
    std::array<u8, 256> backing{};
    bool dirty = false;
    MC146818::core rtc;
    rtc.bind_ram(backing.data(), &dirty, backing.size());
    dirty = false;

    // Lower and upper cells at the same index belong to distinct banks.
    rtc.write_banked(0x70, 0xa0, false);
    rtc.write_banked(0x71, 0x56, false);
    rtc.write_banked(0x72, 0xa0, true);
    rtc.write_banked(0x73, 0x91, true);
    require(dirty && backing[0x20] == 0x56 && backing[0xa0] == 0x91,
            "enabled upper bank must write independent persistent byte");
    require(rtc.index == 0x20 && rtc.extended_index == 0x20 && rtc.nmi_disabled,
            "bank indexes must be independent and port 72 bit 7 share NMI state");
    require(rtc.read_banked(0x71, true) == 0x56 &&
                rtc.read_banked(0x73, true) == 0x91,
            "enabled upper bank reads must not alias the lower bank");

    rtc.write_banked(0x70, 0x21, false);
    require(!rtc.nmi_disabled && rtc.index == 0x21 && rtc.extended_index == 0x20,
            "port 70 must update shared NMI latch without changing upper index");
    rtc.write_banked(0x72, 0xa0, true);
    require(rtc.nmi_disabled && rtc.index == 0x21 && rtc.extended_index == 0x20,
            "port 72 must update shared NMI latch without changing lower index");

    // RTCCFG.CBh bit 2 clear makes 72h/73h aliases of 70h/71h.
    rtc.write_banked(0x72, 0x20, false);
    require(!rtc.nmi_disabled && rtc.index == 0x20 && rtc.extended_index == 0x20,
            "disabled upper index port must alias lower index and shared NMI latch");
    require(rtc.read_banked(0x73, false) == 0x56,
            "disabled upper data port must read lower bank");
    rtc.write_banked(0x73, 0x37, false);
    require(backing[0x20] == 0x37 && backing[0xa0] == 0x91,
            "disabled upper data port must write only lower bank");

    rtc.reset_control();
    require(backing[0xa0] == 0x91 && rtc.extended_index == 0,
            "RTC reset must preserve upper battery RAM and reset its address latch");
    MC146818::core reloaded;
    reloaded.bind_ram(backing.data(), nullptr, backing.size());
    reloaded.write_banked(0x70, 0x20, false);
    reloaded.write_banked(0x72, 0x20, true);
    require(reloaded.read_banked(0x73, true) == 0x91 &&
                reloaded.read_banked(0x71, true) == 0x37,
            "rebinding persisted 256-byte CMOS must retain both banks");

    std::array<u8, 129> legacy{};
    legacy[128] = 0x5a;
    reloaded.bind_ram(legacy.data(), nullptr, 128);
    reloaded.write_banked(0x72, 0x20, true);
    reloaded.write_banked(0x73, 0xcc, true);
    require(reloaded.read_banked(0x73, true) == 0xff && legacy[128] == 0x5a,
            "128-byte backing must reject upper-bank access without overflow");

    std::puts("mc146818-extended: pass");
}
