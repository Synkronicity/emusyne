#include <cstdio>

#include "helpers/report_unmodelled.h"
#include "xbox360_ethernet.h"

namespace XBOX360::ETHERNET {

namespace {
constexpr u32 TX_CONFIG = 0x00, TX_RING0 = 0x04, TX_NEXT = 0x0c, RX_CONFIG = 0x10, RX_RING = 0x14, RX_NEXT = 0x1c,
              INT_STATUS = 0x20, CONFIG = 0x28, MDIO = 0x44;
constexpr u32 MDIO_BUSY = 0x10, MDIO_WRITE = 0x20;

// The PHY: an ICS1893BF (one of the two PHYs Xenon boards carry, the Xenon motherboard wiki and
// Free60 say; the other is a Broadcom BCM5241, PHY ID 0x0143, whose datasheet is not public; the
// 4532 kernel takes either, 0x800BCE14). Its registers' reset values are the ICS1893BF data sheet's
// (Rev. F, 5/13/10, tables 7-5 to 7-13), at PHY address 1:
//   0 Control 0x3000 (100 Mb/s, auto-negotiation on; not isolated, as the address is not 0)
//   1 Status 0x7809 (10/100 abilities, auto-negotiation able; the link down and auto-negotiation
//     not complete, which with the cable unplugged it stays)
//   2, 3 PHY identifier 0x0015, 0xF442 (ICS's OUI 00A0BE, model 4, revision 2)
//   4 Advertisement 0x01E1; 5 the link partner's abilities 0 (none: nothing connected);
//   6 Expansion 0x0004
// Its own registers 16-19 are kept as written; read before written they stop the machine (their
// defaults depend on its strapping pins). 20-31 are "Reserved by IDT": the kernel writes 20 and 21
// anyway; kept, with no effect known.
constexpr u16 CONTROL_DEFAULT = 0x3000, STATUS_UNPLUGGED = 0x7809, ID1 = 0x0015, ID2 = 0xf442, ADVERTISE_DEFAULT = 0x01e1,
              EXPANSION_DEFAULT = 0x0004;
} // namespace

void core::reset() {
    regs.fill(0);
    written = 0;
    phy_reset();
    mdio = 0;
}

void core::phy_reset() {
    phy.fill(0);
    phy[0] = CONTROL_DEFAULT;
    phy[4] = ADVERTISE_DEFAULT;
    phy_written = (1u << 0) | (1u << 4); // these two have their data sheet defaults
}

bool core::mdio_access(u32 value, char *why, size_t why_size) {
    const u32 reg = (value >> 11) & 31, address = (value >> 6) & 31;
    const bool write = value & MDIO_WRITE;
    // The access completes at once: busy reads clear.
    u16 data = 0xffff; // no PHY at this address: the management bus's pull-up
    if (address != PHY_ADDRESS) {
        report_unmodelled("xbox360 Ethernet", "an MDIO access to an address with no PHY: reads 0xFFFF (by address)", address);
    } else if (write) {
        const u16 v = static_cast<u16>(value >> 16);
        switch (reg) {
            case 0:
                if (v & 0x8000) {
                    // Reset: every register to its default; done at once (bit 0.15 self-clears).
                    phy_reset();
                    phy[0] = v & ~0x8200; // the written modes; reset and restart cleared
                } else {
                    phy[0] = v & ~0x0200; // restart auto-negotiation self-clears; with no partner it never completes
                }
                break;
            case 4:
            case 16:
            case 17:
            case 18:
            case 19:
                phy[reg] = v;
                phy_written |= 1u << reg;
                break;
            case 1:
            case 2:
            case 3:
            case 5:
            case 6:
                // Read-only, or command-override writable (bit 16.15): the override is not modelled.
                std::snprintf(why, why_size, "Fast Ethernet: ICS1893BF register %u written (%04x): read-only here (its command override is not modelled)", reg, v);
                return false;
            default:
                if (reg >= 20) {
                    report_unmodelled("xbox360 Ethernet", "an ICS1893BF register reserved by IDT written: kept, no effect known (by register)", reg);
                    phy[reg] = v;
                    phy_written |= 1u << reg;
                    break;
                }
                std::snprintf(why, why_size, "Fast Ethernet: ICS1893BF register %u written (%04x): not in its register set", reg, v);
                return false;
        }
    } else {
        switch (reg) {
            case 1:
                data = STATUS_UNPLUGGED;
                report_unmodelled("xbox360 Ethernet", "PHY status read: the cable unplugged (no link, auto-negotiation not complete)", data);
                break;
            case 2: data = ID1; break;
            case 3: data = ID2; break;
            case 5: data = 0; break;
            case 6: data = EXPANSION_DEFAULT; break;
            default:
                if (!(phy_written & (1u << reg))) {
                    std::snprintf(why, why_size, "Fast Ethernet: ICS1893BF register %u read before written: its default depends on strapping pins, or it is reserved", reg);
                    return false;
                }
                data = phy[reg];
                break;
        }
    }
    mdio = (value & ~(MDIO_BUSY | 0xffff0000u)) | (static_cast<u32>(data) << 16);
    return true;
}

bool core::read(u32 offset, u32 size, u32 &value, char *why, size_t why_size) {
    value = 0;
    if (offset >= 0x80) {
        std::snprintf(why, why_size, "PCI Fast Ethernet BAR0 +0x%x: past the registers (0x80)", offset);
        return false;
    }
    if (size != 4) {
        if (offset < 0x60 || (offset & (size - 1))) {
            std::snprintf(why, why_size, "PCI Fast Ethernet BAR0 +0x%x: a %u-byte read outside the station address", offset, size);
            return false;
        }
        const u32 word = offset >> 2;
        if (!(written & (1u << word))) {
            std::snprintf(why, why_size, "PCI Fast Ethernet BAR0 +0x%x: read before written, and its reset value has no source", offset);
            return false;
        }
        value = (regs[word] >> (8 * (offset & 3))) & (size == 1 ? 0xffu : 0xffffu);
        return true;
    }
    if (offset & 3) {
        std::snprintf(why, why_size, "PCI Fast Ethernet BAR0 +0x%x: an unaligned read", offset);
        return false;
    }
    switch (offset) {
        case MDIO: value = mdio; return true;
        case INT_STATUS:
            // Nothing happens on an unplugged port.
            value = regs[INT_STATUS >> 2];
            return true;
        case TX_NEXT:
        case RX_NEXT:
            // The descriptor the controller would take next: the ring's start, as it never moves.
            value = regs[(offset == TX_NEXT ? TX_RING0 : RX_RING) >> 2];
            report_unmodelled("xbox360 Ethernet", "a ring's next-descriptor register read: the ring's start, as nothing moves (inferred)", offset);
            return true;
    }
    const u32 word = offset >> 2;
    if (!(written & (1u << word))) {
        std::snprintf(why, why_size, "PCI Fast Ethernet BAR0 +0x%x: read before written, and its reset value has no source", offset);
        return false;
    }
    value = regs[word];
    return true;
}

bool core::write(u32 offset, u32 size, u32 value, char *why, size_t why_size) {
    if (offset >= 0x80) {
        std::snprintf(why, why_size, "PCI Fast Ethernet BAR0 +0x%x: past the registers (0x80) (writing %08x)", offset, value);
        return false;
    }
    if (size != 4) {
        if (offset < 0x60 || (offset & (size - 1))) {
            std::snprintf(why, why_size, "PCI Fast Ethernet BAR0 +0x%x: a %u-byte write outside the station address", offset, size);
            return false;
        }
        const u32 word = offset >> 2, shift = 8 * (offset & 3), mask = (size == 1 ? 0xffu : 0xffffu) << shift;
        regs[word] = (regs[word] & ~mask) | ((value << shift) & mask);
        written |= 1u << word;
        return true;
    }
    if (offset & 3) {
        std::snprintf(why, why_size, "PCI Fast Ethernet BAR0 +0x%x: an unaligned write", offset);
        return false;
    }
    const u32 word = offset >> 2;
    switch (offset) {
        case MDIO:
            if (value & MDIO_BUSY) return mdio_access(value, why, why_size);
            mdio = value; // libxenon writes 4, then 0: no access started
            report_unmodelled("xbox360 Ethernet", "the MDIO window written without starting an access: kept", value);
            return true;
        case INT_STATUS:
            regs[word] &= ~value; // nothing is ever set
            written |= 1u << word;
            return true;
        case TX_CONFIG:
            // A ring started (bit 4 ring 0, bit 5 ring 1): a frame queued to send. The cable is
            // unplugged, and nothing may leave the machine; what the MAC does with it has no source.
            if (value & 0x30) {
                std::snprintf(why, why_size,
                              "Fast Ethernet: a transmit started (TX configuration %08x) with the cable unplugged: no frame may leave, and what the controller does with it has no source",
                              value);
                return false;
            }
            break;
        case CONFIG:
            if (value & 0x8000) report_unmodelled("xbox360 Ethernet", "the controller held in reset (+0x28 bit 15)", value);
            break;
        case RX_CONFIG:
            if (value & 1) report_unmodelled("xbox360 Ethernet", "receive enabled: the cable is unplugged, nothing ever arrives", value);
            break;
    }
    regs[word] = value;
    written |= 1u << word;
    report_unmodelled("xbox360 Ethernet", "a register written: kept (by offset)", offset);
    return true;
}

} // namespace XBOX360::ETHERNET
