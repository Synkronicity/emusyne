// The shared EHCI host controller (component/usb/ehci.h) with no device attached, driven as a host
// driver drives it: the capability registers, run/stop and reset with the status bits that follow
// them, FRINDEX counting microframes and the frame list rollover, the async advance doorbell,
// CONFIGFLAG's port routing, PORTSC's write rules, and the interrupt against USBINTR.
#include <cstdio>

#include "component/usb/ehci.h"

namespace {

int failures = 0;
void check(bool ok, const char *what) {
    if (!ok) {
        ++failures;
        std::printf("FAIL: %s\n", what);
    }
}

constexpr u64 MICROFRAME = 400'000;

u32 rd(USB::EHCI::core &e, u32 offset, u64 now = 0, u32 width = 4) {
    const char *why = "";
    u32 v = 0;
    if (!e.read(offset, width, v, now, why)) {
        std::printf("read +0x%x refused: %s\n", offset, why);
        ++failures;
    }
    return v;
}
void wr(USB::EHCI::core &e, u32 offset, u32 value, u64 now = 0) {
    const char *why = "";
    if (!e.write(offset, 4, value, now, why)) {
        std::printf("write +0x%x refused: %s\n", offset, why);
        ++failures;
    }
}

} // namespace

int main() {
    using E = USB::EHCI::core;
    E e{0x20, 4, MICROFRAME};
    e.reset();
    constexpr u32 CMD = 0x20, STS = 0x24, INTR = 0x28, FRINDEX = 0x2c, CONFIG = 0x60, PORTSC = 0x64;

    check(rd(e, 0, 0, 1) == 0x20, "CAPLENGTH read as a byte");
    const char *why = "";
    u32 v;
    check(!e.read(4, 4, v, 0, why), "HCSPARAMS, which no source gives, is refused");

    // Reset state: halted, ITC 8, the companion owning every port.
    check(rd(e, CMD) == 0x00080000 && rd(e, STS) == E::HALTED, "after reset: USBCMD 0x80000, USBSTS halted");
    check(rd(e, PORTSC) == 0x2000, "a port: no device, owned by the companion");

    // Running: not halted, FRINDEX counting microframes; schedules' status following their enables.
    wr(e, CMD, 0x00080000 | E::RUN | E::PERIODIC_ENABLE, 1000);
    check(!(rd(e, STS, 1000) & E::HALTED) && (rd(e, STS, 1000) & E::PERIODIC_STATUS), "running: HCHalted clear, PSS set");
    check(rd(e, FRINDEX, 1000 + 10 * MICROFRAME) == 10, "FRINDEX: ten microframes later, 10");
    // The frame list rollover: 1024 frames (bit 13 toggling).
    e.advance(1000 + 8192 * MICROFRAME);
    check(rd(e, STS, 1000 + 8192 * MICROFRAME) & E::FRAME_ROLLOVER, "a frame list rollover after 1024 frames");
    wr(e, STS, E::FRAME_ROLLOVER, 1000 + 8192 * MICROFRAME);
    check(!(rd(e, STS, 1000 + 8192 * MICROFRAME) & E::FRAME_ROLLOVER), "USBSTS bits clear where written 1");

    // The interrupt: a status bit enabled in USBINTR.
    check(!e.irq(), "no interrupt with nothing pending");
    wr(e, INTR, E::ASYNC_ADVANCE);
    wr(e, CMD, 0x00080000 | E::RUN | E::ASYNC_ENABLE | E::ASYNC_DOORBELL, 2000);
    check((rd(e, STS) & E::ASYNC_ADVANCE) && !(rd(e, CMD) & E::ASYNC_DOORBELL), "the doorbell answered at once, IAAD clear");
    check(e.irq(), "IAA enabled: the interrupt line is up");

    // Halting keeps FRINDEX where it got to.
    const u64 t = 2000 + 77 * MICROFRAME;
    const u32 before = rd(e, FRINDEX, t);
    wr(e, CMD, 0x00080000, t);
    check(rd(e, STS, t) & E::HALTED, "halted again");
    check(rd(e, FRINDEX, t + 1000 * MICROFRAME) == before, "halted: FRINDEX stands still");

    // CONFIGFLAG routes the ports here; PORTSC: change bits write-one-to-clear, enable only cleared.
    wr(e, CONFIG, 1);
    check(!(rd(e, PORTSC) & 0x2000), "CONFIGFLAG set: this controller owns the port");
    wr(e, PORTSC, 0x1000 | 0x100 | 0x4);
    check((rd(e, PORTSC) & 0x1104) == 0x1100, "PORTSC: power and reset kept, enable not settable");
    wr(e, PORTSC, 0x1000);
    check(rd(e, PORTSC) == 0x1000, "the reset ends; with no device the port stays disabled and unconnected");

    // HCRESET.
    wr(e, CMD, E::HCRESET);
    check(rd(e, CMD) == 0x00080000 && rd(e, STS) == E::HALTED && rd(e, CONFIG) == 0 && rd(e, PORTSC) == 0x2000,
          "HCRESET: the operational registers to their defaults");

    if (failures) {
        std::printf("ehci-tests: %d failed\n", failures);
        return 1;
    }
    std::printf("ehci-tests: all passed\n");
    return 0;
}
