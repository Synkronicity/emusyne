// The Xbox 360's Fast Ethernet controller with its cable unplugged (system/xbox360/xbox360_ethernet.h):
// the ICS1893BF PHY through the MDIO window as the 4532 kernel and libxenon reach it (reset, its
// identifier, the status register showing no link), an address with no PHY, and a transmit refused.
#include <cstdio>

#include "system/xbox360/xbox360_ethernet.h"

namespace {

int failures = 0;
void check(bool ok, const char *what) {
    if (!ok) {
        ++failures;
        std::printf("FAIL: %s\n", what);
    }
}

using E = XBOX360::ETHERNET::core;
char why[240];

bool phy_write(E &e, u32 address, u32 reg, u16 data) {
    return e.write(0x44, 4, (static_cast<u32>(data) << 16) | (reg << 11) | (address << 6) | 0x30, why, sizeof why);
}
u16 phy_read(E &e, u32 address, u32 reg) {
    if (!e.write(0x44, 4, (reg << 11) | (address << 6) | 0x10, why, sizeof why)) {
        std::printf("MDIO read of %u refused: %s\n", reg, why);
        ++failures;
        return 0;
    }
    u32 v = 0;
    e.read(0x44, 4, v, why, sizeof why);
    check(!(v & 0x10), "the MDIO access is done at once (busy clear)");
    return static_cast<u16>(v >> 16);
}

} // namespace

int main() {
    E e;
    e.reset();
    // The kernel's sequence: reset the PHY, wait for bit 0.15 to clear, read its identifier.
    check(phy_write(e, 1, 0, 0x9000), "BMCR reset written");
    check(!(phy_read(e, 1, 0) & 0x8000), "the reset is done at once");
    check(phy_read(e, 1, 2) == 0x0015 && phy_read(e, 1, 3) == 0xf442, "the ICS1893BF's identifier");
    // The cable unplugged.
    check(phy_read(e, 1, 1) == 0x7809, "status: no link, auto-negotiation not complete");
    check(phy_read(e, 1, 5) == 0, "no link partner");
    // The kernel's set-up writes, two of them to registers IDT reserves.
    check(phy_write(e, 1, 4, 0x05e1) && phy_read(e, 1, 4) == 0x05e1, "advertisement written and read back");
    check(phy_write(e, 1, 20, 0x4048) && phy_write(e, 1, 21, 0xa000), "reserved registers 20, 21 kept");
    // No PHY at another address: the bus reads all ones.
    check(phy_read(e, 0, 1) == 0xffff, "an address with no PHY reads 0xFFFF");
    // Receive enabled is fine; a transmit started is refused.
    check(e.write(0x10, 4, 0x00101c11, why, sizeof why), "receive enabled");
    check(e.write(0x00, 4, 0x00001c00, why, sizeof why), "transmit configured, no ring started");
    check(!e.write(0x00, 4, 0x00001c11, why, sizeof why), "a transmit started is refused: nothing may leave");
    check(!e.irq(), "never an interrupt");

    if (failures) {
        std::printf("xbox360-ethernet-tests: %d failed\n", failures);
        return 1;
    }
    std::printf("xbox360-ethernet-tests: all passed\n");
    return 0;
}
