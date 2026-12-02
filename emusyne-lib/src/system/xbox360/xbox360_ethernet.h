#pragma once
#include <array>
#include <cstddef>

#include "helpers/int.h"

// The southbridge's Fast Ethernet controller (PCI 1:7.0, BAR0 0xEA001400) and its PHY (an
// ICS1893BF: xbox360_ethernet.cpp), with the cable unplugged: the PHY reports no link and
// auto-negotiation never completes, nothing is ever received, and no frame is ever sent (one queued to send stops the machine: what this MAC does
// with a frame and no carrier has no source, and nothing may leave the machine). By the owner's
// decision (2026-12-02): no network traffic in or out.
//
// Sources, documentation only: libxenon's lwip/xenon/netif/enet.c (which ran on consoles) and the
// Xenon emulator's ETHERNET/Ethernet.h (its register names, from Xbox 360 Linux patches, and
// values it gives as seen on a console), and the 4532 kernel's driver (reset 0x800BACA8, link
// change 0x800BAE18).
//   +0x00 TX configuration: bit 4 starts ring 0, bit 5 ring 1 (libxenon "Q0_START")
//   +0x04, +0x08 the TX rings' descriptors (16 bytes: length, status with bit 31 owned by the
//         controller, buffer, length with bit 31 the ring's last)
//   +0x10 RX configuration; +0x14 the RX ring's descriptors
//   +0x20 interrupt status; +0x24 its mask
//   +0x28 configuration: bit 15 holds the controller in reset (the kernel: 0x04558001, 10 ms,
//         0x04550001)
//   +0x44 the PHY's management (MDIO) window: written (register << 11) | (PHY << 6) | 0x10 to
//         start an access, | 0x20 and data << 16 to write; read, bit 4 busy and the data in 16-31
//   +0x40, +0x50, +0x54, +0x60-+0x7F: settings, the station address and the multicast hash, kept.
namespace XBOX360::ETHERNET {

struct core {
    // libxenon: the PHY at address 1 on a Xenon-family board, 0 on a Corona (bridge revision 0x70
    // or later).
    static constexpr u32 PHY_ADDRESS = 1;

    std::array<u32, 32> regs{};
    u32 written{};
    // The PHY's registers, and which hold a value (a default or a write).
    std::array<u16, 32> phy{};
    u32 phy_written{};
    u32 mdio{}; // the management window as read back

    void reset();
    // A register's little-endian value; false with `why` set where the machine stops. Accesses are
    // 32-bit except the station address's bytes and halfwords (+0x60-+0x7F, kept).
    bool read(u32 offset, u32 size, u32 &value, char *why, size_t why_size);
    bool write(u32 offset, u32 size, u32 value, char *why, size_t why_size);
    // Never: the cable is unplugged.
    bool irq() const { return false; }

private:
    bool mdio_access(u32 value, char *why, size_t why_size);
    void phy_reset();
};

} // namespace XBOX360::ETHERNET
